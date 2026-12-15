#include "core/config.hpp"
#include "core/logger.hpp"
#include "hooks/d3d11_hook.hpp"
#include "hooks/fps_unlocker.hpp"
#include "hooks/hook_manager.hpp"
#include "hooks/p5s_display_features.hpp"
#include "mods/mod_manager.hpp"
#include "mods/plugin_manager.hpp"
#include "mods/rdb_loose_loader.hpp"
#include "mods/texture_override.hpp"
#include "upscaler/upscaler_manager.hpp"
#ifdef P5SMOD_AS_PROXY
#include "proxy/dinput8_proxy.hpp"
#endif

#include <windows.h>
#include <atomic>
#include <filesystem>

namespace {

HMODULE g_selfModule = nullptr;
HANDLE g_initThread = nullptr;
std::atomic<bool> g_shuttingDown{false};

std::filesystem::path GetModuleDirectory(HMODULE module) {
    wchar_t pathBuf[MAX_PATH] = {};
    GetModuleFileNameW(module, pathBuf, MAX_PATH);
    return std::filesystem::path(pathBuf).parent_path();
}

DWORD WINAPI ModInitThread(LPVOID) {
    const auto modDir = GetModuleDirectory(g_selfModule);
    p5s::core::ConfigManager::Load(modDir);

    const auto& cfg = p5s::core::ConfigManager::Get();
    p5s::core::Logger::Initialize(p5s::core::ConfigManager::GetLogPath(), cfg.enableLogging);

    p5s::core::LogInfo("============================================================");
    p5s::core::LogInfo("Seivelun Framework (Seivelun-p5s) v%s initializing...", SEIVELUN_VERSION);
    p5s::core::LogInfo("Module directory: %s | Data directory: %s",
                       modDir.string().c_str(),
                       p5s::core::ConfigManager::GetDataDir().string().c_str());

#ifdef P5SMOD_AS_PROXY
    if (!p5s::proxy::InitializeDInput8Proxy()) {
        p5s::core::LogError("Failed to load real System32\\dinput8.dll!");
    } else {
        p5s::core::LogInfo("Loaded as standalone dinput8.dll proxy.");
    }
#else
    p5s::core::LogInfo("Loaded as ASI plugin (Seivelun.asi).");
#endif

    if (!p5s::hooks::HookManager::Initialize()) {
        p5s::core::LogError("HookManager initialization failed.");
        return 1;
    }

    // Initialize Seivelun Mod Framework (ModManager + RDB Loose-File Loader) before game loads archives
    const auto dataDir = p5s::core::ConfigManager::GetDataDir();
    p5s::mods::ModManager::Get().Initialize(dataDir);
    p5s::mods::TextureOverrideEngine::Get().SetDumpDirectory(dataDir);
    p5s::mods::TextureOverrideEngine::Get().SetDumpEnabled(cfg.dumpTextures);
    p5s::mods::RdbLooseLoader::Get().Initialize();

    // Apply Custom Resolution table patch before game creates its window/SwapChain (if enabled)
    p5s::hooks::P5SDisplayFeatures::Get().TryApplyStartupCustomResolution();

    // Wait briefly until d3d11.dll is mapped or initialize hooks directly
    for (int i = 0; i < 100 && !g_shuttingDown.load(); ++i) {
        if (GetModuleHandleW(L"d3d11.dll") != nullptr) {
            break;
        }
        Sleep(50);
    }

    if (!g_shuttingDown.load()) {
        if (p5s::hooks::D3D11Hook::Get().Initialize()) {
            p5s::core::LogInfo("D3D11/DXGI hooks armed. Waiting for game SwapChain::Present...");
            for (int i = 0; i < 100 && !g_shuttingDown.load(); ++i) {
                Sleep(100);
            }
            if (!g_shuttingDown.load()) {
                p5s::hooks::D3D11Hook::Get().LogWatchdogDiagnostics();
            }
        } else {
            p5s::core::LogError("Failed to install D3D11/DXGI hooks.");
        }
    }

    return 0;
}

void ShutdownAll() {
    g_shuttingDown.store(true);
    p5s::mods::PluginManager::Get().Shutdown();
    p5s::upscaler::UpscalerManager::Get().Shutdown();
    p5s::hooks::P5SDisplayFeatures::Get().Shutdown();
    p5s::hooks::FpsUnlocker::Get().Shutdown();
    p5s::mods::TextureOverrideEngine::Get().Shutdown();
    p5s::mods::RdbLooseLoader::Get().Shutdown();
    p5s::hooks::D3D11Hook::Get().Shutdown();
    p5s::hooks::HookManager::Shutdown();
    p5s::core::LogInfo("Seivelun shutdown complete.");
    p5s::core::Logger::Shutdown();
#ifdef P5SMOD_AS_PROXY
    p5s::proxy::ShutdownDInput8Proxy();
#endif
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID lpReserved) {
    if (ulReasonForCall == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        g_initThread = CreateThread(nullptr, 0, ModInitThread, nullptr, 0, nullptr);
    } else if (ulReasonForCall == DLL_PROCESS_DETACH) {
        if (lpReserved == nullptr) {
            if (g_initThread) {
                WaitForSingleObject(g_initThread, 1000);
                CloseHandle(g_initThread);
                g_initThread = nullptr;
            }
            ShutdownAll();
        }
    }
    return TRUE;
}
