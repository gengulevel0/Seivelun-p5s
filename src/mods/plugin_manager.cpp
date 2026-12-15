#include "mods/plugin_manager.hpp"
#include "mods/mod_manager.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"
#include "hooks/d3d11_hook.hpp"
#include "hooks/hook_manager.hpp"
#include "ui/i18n.hpp"
#include "ui/overlay.hpp"

#include <imgui.h>
#include <algorithm>
#include <array>
#include <unordered_set>

#ifndef SEIVELUN_GAME_ID
#define SEIVELUN_GAME_ID "p5s"
#endif

namespace p5s::mods {

namespace {

constexpr uint32_t kSteamV103TimeDateStamp = 0x6152B712u;

std::string PathToUtf8(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

// ============================================================================
// Plain-C POD SEH Sandbox Wrappers (no C++ objects with destructors -> zero C2712)
// Catches both Windows hardware faults (0xC0000005, etc.) and uncaught C++
// exceptions crossing the plugin DLL boundary (0xE06D7363).
// ============================================================================

struct SehCallResult {
    bool faulted;
    uint32_t code;
    uintptr_t address;
};

int CaptureSehException(EXCEPTION_POINTERS* ep, uint32_t* outCode, uintptr_t* outAddr) {
    if (ep && ep->ExceptionRecord) {
        if (outCode) *outCode = static_cast<uint32_t>(ep->ExceptionRecord->ExceptionCode);
        if (outAddr) *outAddr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

SehCallResult SehInvokeInit(
    SeivelunPluginInitFn fn,
    const SeivelunHostApi* api,
    const SeivelunPluginContext* ctx,
    bool* outOk) {
    SehCallResult res{ false, 0u, 0u };
    if (outOk) *outOk = false;
    __try {
        const bool ok = fn(api, ctx);
        if (outOk) *outOk = ok;
    } __except (CaptureSehException(GetExceptionInformation(), &res.code, &res.address)) {
        res.faulted = true;
    }
    return res;
}

SehCallResult SehInvokeShutdown(SeivelunPluginShutdownFn fn) {
    SehCallResult res{ false, 0u, 0u };
    __try {
        fn();
    } __except (CaptureSehException(GetExceptionInformation(), &res.code, &res.address)) {
        res.faulted = true;
    }
    return res;
}

SehCallResult SehInvokeDrawUi(SeivelunDrawUiFn fn, void* userData) {
    SehCallResult res{ false, 0u, 0u };
    __try {
        fn(userData);
    } __except (CaptureSehException(GetExceptionInformation(), &res.code, &res.address)) {
        res.faulted = true;
    }
    return res;
}

SehCallResult SehInvokeFrame(SeivelunFrameFn fn, float deltaSeconds, void* userData) {
    SehCallResult res{ false, 0u, 0u };
    __try {
        fn(deltaSeconds, userData);
    } __except (CaptureSehException(GetExceptionInformation(), &res.code, &res.address)) {
        res.faulted = true;
    }
    return res;
}

SehCallResult SehInvokeLayout(SeivelunLayoutSubmitFn fn, void* layoutSelf, uint32_t vtblRva, void* userData) {
    SehCallResult res{ false, 0u, 0u };
    __try {
        fn(layoutSelf, vtblRva, userData);
    } __except (CaptureSehException(GetExceptionInformation(), &res.code, &res.address)) {
        res.faulted = true;
    }
    return res;
}

SehCallResult SehInvokeWndProc(
    SeivelunWndProcFn fn,
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    void* userData,
    bool* outConsumed) {
    SehCallResult res{ false, 0u, 0u };
    if (outConsumed) *outConsumed = false;
    __try {
        const bool consumed = fn(hwnd, msg, wParam, lParam, userData);
        if (outConsumed) *outConsumed = consumed;
    } __except (CaptureSehException(GetExceptionInformation(), &res.code, &res.address)) {
        res.faulted = true;
    }
    return res;
}

} // namespace

PluginManager& PluginManager::Get() {
    static PluginManager instance;
    return instance;
}

void PluginManager::EnsureHostApiInitialized() {
    if (m_apiInitialized) {
        return;
    }

    m_hostApi = {};
    // ---- ABI v1 ----
    m_hostApi.apiVersion = SEIVELUN_PLUGIN_API_VERSION;
    m_hostApi.structSize = sizeof(SeivelunHostApi);
    m_hostApi.frameworkVersion = SEIVELUN_VERSION;

    if (const auto mod = core::memory::GetMainModuleInfo(); mod.has_value()) {
        m_hostApi.gameBase = mod->base;
        m_hostApi.gameTimeDateStamp = mod->timeDateStamp;
        m_hostApi.isSteamV103 = (mod->timeDateStamp == kSteamV103TimeDateStamp);
        m_gameExeNameStorage = mod->moduleName;
        m_hostApi.gameImageSize = mod->size;
    }

    m_hostApi.GetActiveLanguage = &ApiGetActiveLanguage;
    m_hostApi.GetUiScale = &ApiGetUiScale;
    m_hostApi.IsMainMenuVisible = &ApiIsMainMenuVisible;
    m_hostApi.GetImGuiContext = &ApiGetImGuiContext;
    m_hostApi.GetImGuiAllocators = &ApiGetImGuiAllocators;
    m_hostApi.AddFontGlyphText = &ApiAddFontGlyphText;
    m_hostApi.LogInfo = &ApiLogInfo;
    m_hostApi.LogWarn = &ApiLogWarn;
    m_hostApi.LogError = &ApiLogError;
    m_hostApi.SafeReadBytes = &ApiSafeReadBytes;
    m_hostApi.SafeWriteBytes = &ApiSafeWriteBytes;
    m_hostApi.CreateAndEnableHook = &ApiCreateAndEnableHook;
    m_hostApi.DisableAndRemoveHook = &ApiDisableAndRemoveHook;
    m_hostApi.RegisterMenuSection = &ApiRegisterMenuSection;
    m_hostApi.RegisterOverlayWindow = &ApiRegisterOverlayWindow;
    m_hostApi.RegisterLayoutObserver = &ApiRegisterLayoutObserver;
    m_hostApi.RegisterWndProcObserver = &ApiRegisterWndProcObserver;
    m_hostApi.UnregisterAll = &ApiUnregisterAll;
    m_hostApi.SetPluginWantsInput = &ApiSetPluginWantsInput;

    // ---- ABI v2 ----
    m_hostApi.gameId = SEIVELUN_GAME_ID;
    m_hostApi.gameExeName = m_gameExeNameStorage.c_str();
    m_hostApi.PatternScan = &ApiPatternScan;
    m_hostApi.GetD3D11Device = &ApiGetD3D11Device;
    m_hostApi.GetD3D11Context = &ApiGetD3D11Context;
    m_hostApi.GetGameHwnd = &ApiGetGameHwnd;
    m_hostApi.RegisterFrameObserver = &ApiRegisterFrameObserver;
    m_hostApi.RegisterService = &ApiRegisterService;
    m_hostApi.GetService = &ApiGetService;

    m_apiInitialized = true;
}

void PluginManager::SyncWithMods(
    const std::vector<ModEntry>& mods,
    const std::filesystem::path& dataDir,
    bool loaderEnabled) {
    std::lock_guard<std::mutex> lock(m_loadMutex);
    EnsureHostApiInitialized();

    std::unordered_set<std::string> desiredEnabled;
    if (loaderEnabled) {
        for (const auto& m : mods) {
            if (m.enabled && m.compatible && !m.pluginPath.empty()) {
                desiredEnabled.insert(m.folderName);
            }
        }
    }

    // 1. Unload plugins that are no longer present, incompatible, or disabled
    for (auto it = m_loadedPlugins.begin(); it != m_loadedPlugins.end();) {
        if (desiredEnabled.find(it->first) == desiredEnabled.end()) {
            UnloadPluginLocked(it->second);
            it = m_loadedPlugins.erase(it);
        } else {
            ++it;
        }
    }

    // Clear fault state for any disabled/removed plugin so user can cleanly retry on re-enable
    if (m_faultedCount.load(std::memory_order_acquire) > 0u) {
        std::unique_lock faultLock(m_faultMutex);
        for (auto it = m_faultedPlugins.begin(); it != m_faultedPlugins.end();) {
            if (desiredEnabled.find(it->first) == desiredEnabled.end()) {
                it = m_faultedPlugins.erase(it);
            } else {
                ++it;
            }
        }
        m_faultedCount.store(static_cast<uint32_t>(m_faultedPlugins.size()), std::memory_order_release);
    }

    // 2. Load newly enabled & compatible plugins (in mod priority order)
    if (loaderEnabled) {
        for (const auto& m : mods) {
            if (!m.enabled || !m.compatible || m.pluginPath.empty()) {
                continue;
            }
            if (m_loadedPlugins.find(m.folderName) != m_loadedPlugins.end()) {
                continue;
            }
            if (IsPluginFaultedFast(m.folderName)) {
                continue;
            }
            LoadPluginLocked(m, dataDir);
        }
    }
}

bool PluginManager::LoadPluginLocked(const ModEntry& mod, const std::filesystem::path& dataDir) {
    std::error_code ec;
    if (!std::filesystem::exists(mod.pluginPath, ec)) {
        core::LogWarn("[PluginManager] Plugin DLL not found for mod '%s': %s",
                      mod.folderName.c_str(), PathToUtf8(mod.pluginPath).c_str());
        return false;
    }

    HMODULE hMod = LoadLibraryW(mod.pluginPath.wstring().c_str());
    if (!hMod) {
        core::LogError("[PluginManager] LoadLibraryW failed for '%s' (err=%lu).",
                       PathToUtf8(mod.pluginPath).c_str(), GetLastError());
        return false;
    }

    auto initFn = reinterpret_cast<SeivelunPluginInitFn>(GetProcAddress(hMod, "SeivelunPlugin_Init"));
    auto shutdownFn = reinterpret_cast<SeivelunPluginShutdownFn>(GetProcAddress(hMod, "SeivelunPlugin_Shutdown"));
    if (!initFn) {
        core::LogError("[PluginManager] '%s' does not export SeivelunPlugin_Init; unloading.",
                       PathToUtf8(mod.pluginPath).c_str());
        FreeLibrary(hMod);
        return false;
    }

    const std::string modDirUtf8 = PathToUtf8(mod.rootDir);
    const std::string dataDirUtf8 = PathToUtf8(dataDir);
    SeivelunPluginContext ctx{};
    ctx.structSize = sizeof(SeivelunPluginContext);
    ctx.pluginId = mod.folderName.c_str();
    ctx.modDirUtf8 = modDirUtf8.c_str();
    ctx.dataDirUtf8 = dataDirUtf8.c_str();

    bool ok = false;
    const SehCallResult callRes = SehInvokeInit(initFn, &m_hostApi, &ctx, &ok);
    if (callRes.faulted) {
        HandlePluginFault(mod.folderName, "Init", callRes.code, callRes.address);
        FreeLibrary(hMod);
        return false;
    }

    if (!ok) {
        core::LogWarn("[PluginManager] Plugin '%s' returned false from SeivelunPlugin_Init; unloading.",
                      mod.folderName.c_str());
        UnregisterAllForPlugin(mod.folderName);
        FreeLibrary(hMod);
        return false;
    }

    LoadedPlugin loaded{};
    loaded.pluginId = mod.folderName;
    loaded.dllPath = mod.pluginPath;
    loaded.module = hMod;
    loaded.shutdownFn = shutdownFn;
    m_loadedPlugins[mod.folderName] = std::move(loaded);

    core::LogInfo("[PluginManager] Loaded native plugin '%s' (%s, SDK v%u).",
                  mod.folderName.c_str(), mod.pluginFileName.c_str(), SEIVELUN_PLUGIN_API_VERSION);
    return true;
}

void PluginManager::UnloadPluginLocked(LoadedPlugin& plugin) {
    core::LogInfo("[PluginManager] Unloading native plugin '%s'...", plugin.pluginId.c_str());
    UnregisterAllForPlugin(plugin.pluginId);
    // Drain any in-flight callback invocations across UI / WndProc / render threads before teardown.
    {
        std::unique_lock execBarrier(m_execMutex);
    }
    if (plugin.shutdownFn) {
        const SehCallResult callRes = SehInvokeShutdown(plugin.shutdownFn);
        if (callRes.faulted) {
            core::LogError("[PluginManager] SEH fault inside SeivelunPlugin_Shutdown of '%s' (code=0x%08X, addr=0x%llX)!",
                           plugin.pluginId.c_str(),
                           callRes.code,
                           static_cast<unsigned long long>(callRes.address));
        }
    }
    UnregisterAllForPlugin(plugin.pluginId);
    {
        std::unique_lock execBarrier(m_execMutex);
    }
    if (plugin.module) {
        FreeLibrary(plugin.module);
        plugin.module = nullptr;
    }
}

void PluginManager::Shutdown() {
    std::lock_guard<std::mutex> lock(m_loadMutex);
    for (auto& kv : m_loadedPlugins) {
        UnloadPluginLocked(kv.second);
    }
    m_loadedPlugins.clear();
    {
        std::unique_lock faultLock(m_faultMutex);
        m_faultedPlugins.clear();
        m_faultedCount.store(0u, std::memory_order_release);
    }
}

bool PluginManager::IsPluginLoaded(const std::string& folderName) const {
    return GetPluginStatus(folderName).loaded;
}

PluginRuntimeStatus PluginManager::GetPluginStatus(const std::string& folderName) const {
    PluginRuntimeStatus status{};
    {
        std::lock_guard<std::mutex> lock(m_loadMutex);
        status.loaded = (m_loadedPlugins.find(folderName) != m_loadedPlugins.end());
    }
    if (m_faultedCount.load(std::memory_order_acquire) > 0u) {
        std::shared_lock faultLock(m_faultMutex);
        auto it = m_faultedPlugins.find(folderName);
        if (it != m_faultedPlugins.end()) {
            status.faulted = true;
            status.faultCode = it->second.code;
            status.faultSite = it->second.site;
            status.loaded = false;
        }
    }
    return status;
}

uint32_t PluginManager::GetLoadedPluginCount() const {
    std::lock_guard<std::mutex> lock(m_loadMutex);
    if (m_faultedCount.load(std::memory_order_acquire) == 0u) {
        return static_cast<uint32_t>(m_loadedPlugins.size());
    }
    std::shared_lock faultLock(m_faultMutex);
    uint32_t active = 0;
    for (const auto& kv : m_loadedPlugins) {
        if (m_faultedPlugins.find(kv.first) == m_faultedPlugins.end()) {
            ++active;
        }
    }
    return active;
}

bool PluginManager::IsPluginFaultedFast(const std::string& pluginId) const {
    if (m_faultedCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    std::shared_lock lock(m_faultMutex);
    return m_faultedPlugins.find(pluginId) != m_faultedPlugins.end();
}

void PluginManager::HandlePluginFault(const std::string& pluginId, const char* site, uint32_t code, uintptr_t address) {
    const char* siteName = site ? site : "Unknown";
    {
        std::unique_lock lock(m_faultMutex);
        m_faultedPlugins[pluginId] = FaultInfo{ code, address, siteName };
        m_faultedCount.store(static_cast<uint32_t>(m_faultedPlugins.size()), std::memory_order_release);
    }
    core::LogError(
        "[PluginManager] FAULT in plugin '%s' during %s (code=0x%08X, addr=0x%llX)! "
        "Circuit-breaker tripped: isolating plugin callbacks and services to keep the game alive.",
        pluginId.c_str(),
        siteName,
        code,
        static_cast<unsigned long long>(address)
    );
    UnregisterAllForPlugin(pluginId);
}

void PluginManager::UnregisterAllForPlugin(const std::string& pluginId) {
    bool inputChanged = false;
    {
        std::unique_lock lock(m_cbMutex);
        auto removeById = [&](auto& vec) {
            vec.erase(
                std::remove_if(vec.begin(), vec.end(),
                               [&](const auto& e) { return e.pluginId == pluginId; }),
                vec.end());
        };
        removeById(m_menuSections);
        removeById(m_overlayWindows);
        removeById(m_frameObservers);
        removeById(m_layoutObservers);
        removeById(m_wndProcObservers);

        for (auto it = m_services.begin(); it != m_services.end();) {
            if (it->second.pluginId == pluginId) {
                it = m_services.erase(it);
            } else {
                ++it;
            }
        }

        if (m_pluginsWantingInput.erase(pluginId) > 0) {
            inputChanged = true;
        }
        m_frameObserverCount.store(static_cast<uint32_t>(m_frameObservers.size()), std::memory_order_release);
        m_layoutObserverCount.store(static_cast<uint32_t>(m_layoutObservers.size()), std::memory_order_release);
        m_wndProcObserverCount.store(static_cast<uint32_t>(m_wndProcObservers.size()), std::memory_order_release);
        m_overlayWindowCount.store(static_cast<uint32_t>(m_overlayWindows.size()), std::memory_order_release);
        m_inputRequestCount.store(static_cast<uint32_t>(m_pluginsWantingInput.size()), std::memory_order_release);
    }
    if (inputChanged) {
        hooks::D3D11Hook::Get().OnOverlayVisibilityChanged(ui::Overlay::Get().IsVisible());
    }
}

void PluginManager::DrawMenuSections(float uiScale) {
    std::shared_lock execLock(m_execMutex);
    std::vector<MenuSectionEntry> snapshot;
    {
        std::shared_lock lock(m_cbMutex);
        if (m_menuSections.empty()) {
            return;
        }
        snapshot = m_menuSections;
    }
    for (const auto& entry : snapshot) {
        if (!entry.drawFn || IsPluginFaultedFast(entry.pluginId)) continue;
        if (ImGui::CollapsingHeader(entry.title.c_str())) {
            ImGui::Indent(6.0f * uiScale);
            const SehCallResult res = SehInvokeDrawUi(entry.drawFn, entry.userData);
            ImGui::Unindent(6.0f * uiScale);
            ImGui::Spacing();
            if (res.faulted) {
                HandlePluginFault(entry.pluginId, "MenuSection", res.code, res.address);
            }
        }
    }
}

void PluginManager::DrawPluginMenuSection(const std::string& pluginId, float uiScale) {
    if (IsPluginFaultedFast(pluginId)) {
        return;
    }
    std::shared_lock execLock(m_execMutex);
    std::vector<MenuSectionEntry> matches;
    {
        std::shared_lock lock(m_cbMutex);
        for (const auto& entry : m_menuSections) {
            if (entry.pluginId == pluginId && entry.drawFn) {
                matches.push_back(entry);
            }
        }
    }
    for (size_t i = 0; i < matches.size(); ++i) {
        const auto& entry = matches[i];
        if (IsPluginFaultedFast(entry.pluginId)) {
            break;
        }
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::TreeNodeEx(entry.title.c_str(),
                              ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth)) {
            ImGui::Spacing();
            const SehCallResult res = SehInvokeDrawUi(entry.drawFn, entry.userData);
            ImGui::Spacing();
            ImGui::TreePop();
            if (res.faulted) {
                HandlePluginFault(entry.pluginId, "MenuSection", res.code, res.address);
            }
        }
        ImGui::PopID();
        (void)uiScale;
    }
}

void PluginManager::DrawOverlayWindows() {
    if (m_overlayWindowCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::shared_lock execLock(m_execMutex);
    std::vector<OverlayWindowEntry> snapshot;
    {
        std::shared_lock lock(m_cbMutex);
        if (m_overlayWindows.empty()) {
            return;
        }
        snapshot = m_overlayWindows;
    }
    for (const auto& entry : snapshot) {
        if (!entry.drawFn || IsPluginFaultedFast(entry.pluginId)) continue;
        const SehCallResult res = SehInvokeDrawUi(entry.drawFn, entry.userData);
        if (res.faulted) {
            HandlePluginFault(entry.pluginId, "OverlayWindow", res.code, res.address);
        }
    }
}

bool PluginManager::HasOverlayWindows() const {
    return m_overlayWindowCount.load(std::memory_order_acquire) > 0u;
}

bool PluginManager::AnyPluginWantsInput() const {
    return m_inputRequestCount.load(std::memory_order_acquire) > 0u;
}

void PluginManager::DispatchFrame(float deltaSeconds) {
    if (m_frameObserverCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::shared_lock execLock(m_execMutex);
    std::vector<FrameObserverEntry> snapshot;
    {
        std::shared_lock lock(m_cbMutex);
        if (m_frameObservers.empty()) {
            return;
        }
        snapshot = m_frameObservers;
    }
    for (const auto& obs : snapshot) {
        if (!obs.fn || IsPluginFaultedFast(obs.pluginId)) continue;
        const SehCallResult res = SehInvokeFrame(obs.fn, deltaSeconds, obs.userData);
        if (res.faulted) {
            HandlePluginFault(obs.pluginId, "FrameObserver", res.code, res.address);
        }
    }
}

void PluginManager::DispatchLayoutSubmit(void* layoutSelf, uint32_t vtblRva) {
    if (m_layoutObserverCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::shared_lock execLock(m_execMutex);

    // Zero-heap fast path for up to 8 layout observers; never hold m_cbMutex across callbacks
    // so HandlePluginFault can safely unregister without deadlocking.
    constexpr size_t kInlineCap = 8;
    std::array<LayoutObserverEntry, kInlineCap> inlineBuf{};
    size_t inlineCount = 0;
    std::vector<LayoutObserverEntry> overflowBuf;
    {
        std::shared_lock lock(m_cbMutex);
        const size_t n = m_layoutObservers.size();
        if (n == 0) {
            return;
        }
        if (n <= kInlineCap) {
            for (size_t i = 0; i < n; ++i) {
                inlineBuf[i] = m_layoutObservers[i];
            }
            inlineCount = n;
        } else {
            overflowBuf = m_layoutObservers;
        }
    }

    const LayoutObserverEntry* entries = overflowBuf.empty() ? inlineBuf.data() : overflowBuf.data();
    const size_t count = overflowBuf.empty() ? inlineCount : overflowBuf.size();
    for (size_t i = 0; i < count; ++i) {
        const auto& obs = entries[i];
        if (!obs.fn || IsPluginFaultedFast(obs.pluginId)) continue;
        const SehCallResult res = SehInvokeLayout(obs.fn, layoutSelf, vtblRva, obs.userData);
        if (res.faulted) {
            HandlePluginFault(obs.pluginId, "LayoutObserver", res.code, res.address);
        }
    }
}

bool PluginManager::DispatchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (m_wndProcObserverCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    std::shared_lock execLock(m_execMutex);
    std::vector<WndProcObserverEntry> snapshot;
    {
        std::shared_lock lock(m_cbMutex);
        if (m_wndProcObservers.empty()) {
            return false;
        }
        snapshot = m_wndProcObservers;
    }
    for (const auto& obs : snapshot) {
        if (!obs.fn || IsPluginFaultedFast(obs.pluginId)) continue;
        bool consumed = false;
        const SehCallResult res = SehInvokeWndProc(obs.fn, hwnd, msg, wParam, lParam, obs.userData, &consumed);
        if (res.faulted) {
            HandlePluginFault(obs.pluginId, "WndProc", res.code, res.address);
            continue;
        }
        if (consumed) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// C ABI Host API Implementations (v1 + v2)
// ============================================================================

int PluginManager::ApiGetActiveLanguage() {
    return static_cast<int>(ui::GetActiveLanguage());
}

float PluginManager::ApiGetUiScale() {
    return std::clamp(core::ConfigManager::Get().uiScale, 0.75f, 1.60f);
}

bool PluginManager::ApiIsMainMenuVisible() {
    return ui::Overlay::Get().IsMainMenuVisible();
}

void* PluginManager::ApiGetImGuiContext() {
    return ImGui::GetCurrentContext();
}

void PluginManager::ApiGetImGuiAllocators(void** outAllocFn, void** outFreeFn, void** outUserData) {
    ImGuiMemAllocFunc allocFn = nullptr;
    ImGuiMemFreeFunc freeFn = nullptr;
    void* userData = nullptr;
    ImGui::GetAllocatorFunctions(&allocFn, &freeFn, &userData);
    if (outAllocFn)  *outAllocFn  = reinterpret_cast<void*>(allocFn);
    if (outFreeFn)   *outFreeFn   = reinterpret_cast<void*>(freeFn);
    if (outUserData) *outUserData = userData;
}

void PluginManager::ApiAddFontGlyphText(const char* utf8Text) {
    if (utf8Text && *utf8Text) {
        ui::Overlay::Get().AddExtraGlyphText(utf8Text);
    }
}

void PluginManager::ApiLogInfo(const char* msg) {
    if (msg) core::LogInfo("%s", msg);
}

void PluginManager::ApiLogWarn(const char* msg) {
    if (msg) core::LogWarn("%s", msg);
}

void PluginManager::ApiLogError(const char* msg) {
    if (msg) core::LogError("%s", msg);
}

bool PluginManager::ApiSafeReadBytes(uintptr_t addr, void* outBuf, size_t len) {
    return core::memory::SafeReadBytes(addr, static_cast<uint8_t*>(outBuf), len);
}

bool PluginManager::ApiSafeWriteBytes(uintptr_t addr, const void* data, size_t len) {
    return core::memory::SafeWriteBytes(addr, static_cast<const uint8_t*>(data), len);
}

bool PluginManager::ApiCreateAndEnableHook(void* target, void* detour, void** outOriginal, const char* name) {
    return hooks::HookManager::CreateAndEnable(target, detour, outOriginal, name ? name : "PluginHook");
}

bool PluginManager::ApiDisableAndRemoveHook(void* target, const char* name) {
    return hooks::HookManager::DisableAndRemove(target, name ? name : "PluginHook");
}

bool PluginManager::ApiRegisterMenuSection(const char* pluginId, const char* displayTitle, SeivelunDrawUiFn drawFn, void* userData) {
    if (!pluginId || !displayTitle || !drawFn) return false;
    auto& self = Get();
    std::unique_lock lock(self.m_cbMutex);
    self.m_menuSections.push_back({ pluginId, displayTitle, drawFn, userData });
    return true;
}

bool PluginManager::ApiRegisterOverlayWindow(const char* pluginId, SeivelunDrawUiFn drawFn, void* userData) {
    if (!pluginId || !drawFn) return false;
    auto& self = Get();
    std::unique_lock lock(self.m_cbMutex);
    self.m_overlayWindows.push_back({ pluginId, drawFn, userData });
    self.m_overlayWindowCount.store(static_cast<uint32_t>(self.m_overlayWindows.size()), std::memory_order_release);
    return true;
}

bool PluginManager::ApiRegisterLayoutObserver(const char* pluginId, SeivelunLayoutSubmitFn fn, void* userData) {
    if (!pluginId || !fn) return false;
    auto& self = Get();
    std::unique_lock lock(self.m_cbMutex);
    self.m_layoutObservers.push_back({ pluginId, fn, userData });
    self.m_layoutObserverCount.store(static_cast<uint32_t>(self.m_layoutObservers.size()), std::memory_order_release);
    return true;
}

bool PluginManager::ApiRegisterWndProcObserver(const char* pluginId, SeivelunWndProcFn fn, void* userData) {
    if (!pluginId || !fn) return false;
    auto& self = Get();
    std::unique_lock lock(self.m_cbMutex);
    self.m_wndProcObservers.push_back({ pluginId, fn, userData });
    self.m_wndProcObserverCount.store(static_cast<uint32_t>(self.m_wndProcObservers.size()), std::memory_order_release);
    return true;
}

void PluginManager::ApiUnregisterAll(const char* pluginId) {
    if (!pluginId) return;
    Get().UnregisterAllForPlugin(pluginId);
}

void PluginManager::ApiSetPluginWantsInput(const char* pluginId, bool wantsInput) {
    if (!pluginId) return;
    auto& self = Get();
    const bool prevVisible = ui::Overlay::Get().IsVisible();
    {
        std::unique_lock lock(self.m_cbMutex);
        if (wantsInput) {
            self.m_pluginsWantingInput.insert(pluginId);
        } else {
            self.m_pluginsWantingInput.erase(pluginId);
        }
        self.m_inputRequestCount.store(static_cast<uint32_t>(self.m_pluginsWantingInput.size()), std::memory_order_release);
    }
    const bool nowVisible = ui::Overlay::Get().IsVisible();
    if (prevVisible != nowVisible) {
        hooks::D3D11Hook::Get().OnOverlayVisibilityChanged(nowVisible);
    }
}

// ---- ABI v2 thunks ----

size_t PluginManager::ApiPatternScan(
    uintptr_t start,
    size_t size,
    const char* idaPattern,
    uintptr_t* outMatches,
    size_t maxMatches) {
    if (!idaPattern || !*idaPattern || !outMatches || maxMatches == 0) {
        return 0;
    }
    uintptr_t scanStart = start;
    size_t scanSize = size;
    if (scanStart == 0 || scanSize == 0) {
        auto& self = Get();
        if (scanStart == 0) scanStart = self.m_hostApi.gameBase;
        if (scanSize == 0) scanSize = self.m_hostApi.gameImageSize;
    }
    if (scanStart == 0 || scanSize == 0) {
        return 0;
    }
    const auto matches = core::memory::PatternScan(scanStart, scanSize, idaPattern, maxMatches);
    const size_t count = std::min(matches.size(), maxMatches);
    for (size_t i = 0; i < count; ++i) {
        outMatches[i] = matches[i];
    }
    return count;
}

void* PluginManager::ApiGetD3D11Device() {
    return hooks::D3D11Hook::Get().GetDevice();
}

void* PluginManager::ApiGetD3D11Context() {
    return hooks::D3D11Hook::Get().GetContext();
}

HWND PluginManager::ApiGetGameHwnd() {
    return hooks::D3D11Hook::Get().GetGameWindow();
}

bool PluginManager::ApiRegisterFrameObserver(const char* pluginId, SeivelunFrameFn fn, void* userData) {
    if (!pluginId || !fn) return false;
    auto& self = Get();
    std::unique_lock lock(self.m_cbMutex);
    self.m_frameObservers.push_back({ pluginId, fn, userData });
    self.m_frameObserverCount.store(static_cast<uint32_t>(self.m_frameObservers.size()), std::memory_order_release);
    return true;
}

bool PluginManager::ApiRegisterService(
    const char* pluginId,
    const char* serviceName,
    void* ifacePtr,
    uint32_t ifaceVersion) {
    if (!pluginId || !*pluginId || !serviceName || !*serviceName || !ifacePtr) {
        return false;
    }
    auto& self = Get();
    {
        std::unique_lock lock(self.m_cbMutex);
        self.m_services[serviceName] = ServiceEntry{ pluginId, ifacePtr, ifaceVersion };
    }
    core::LogInfo("[PluginManager] Plugin '%s' published service '%s' (v%u).",
                  pluginId, serviceName, ifaceVersion);
    return true;
}

void* PluginManager::ApiGetService(const char* serviceName, uint32_t* outIfaceVersion) {
    if (outIfaceVersion) *outIfaceVersion = 0u;
    if (!serviceName || !*serviceName) {
        return nullptr;
    }
    auto& self = Get();
    std::shared_lock lock(self.m_cbMutex);
    const auto it = self.m_services.find(serviceName);
    if (it == self.m_services.end()) {
        return nullptr;
    }
    if (outIfaceVersion) {
        *outIfaceVersion = it->second.ifaceVersion;
    }
    return it->second.ifacePtr;
}

} // namespace p5s::mods
