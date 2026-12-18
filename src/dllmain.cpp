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
#include "proxy/xinput1_3_proxy.hpp"
#endif

#include <windows.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

HMODULE g_selfModule = nullptr;
HANDLE g_initThread = nullptr;
HANDLE g_instanceMutex = nullptr;
std::atomic<bool> g_shuttingDown{false};
std::atomic<bool> g_coreInitialized{false};

std::filesystem::path GetModuleDirectory(HMODULE module) {
    wchar_t pathBuf[MAX_PATH] = {};
    GetModuleFileNameW(module, pathBuf, MAX_PATH);
    return std::filesystem::path(pathBuf).parent_path();
}

bool FileContainsAsciiMarker(const std::filesystem::path& filePath, const char* marker) {
    if (!marker || !*marker) {
        return false;
    }
    const size_t markerLen = std::strlen(marker);
    std::ifstream file(filePath, std::ios::binary);
    if (!file) {
        return false;
    }

    constexpr size_t kChunkSize = 64 * 1024;
    std::vector<char> buffer(kChunkSize + markerLen);
    size_t carry = 0;

    while (file) {
        file.read(buffer.data() + carry, static_cast<std::streamsize>(kChunkSize));
        const size_t bytesRead = static_cast<size_t>(file.gcount());
        const size_t total = carry + bytesRead;
        if (total < markerLen) {
            break;
        }

        const char* data = buffer.data();
        const size_t limit = total - markerLen;
        for (size_t i = 0; i <= limit; ++i) {
            if (data[i] == marker[0] && std::memcmp(data + i, marker, markerLen) == 0) {
                return true;
            }
        }

        carry = markerLen - 1;
        std::memmove(buffer.data(), data + total - carry, carry);
    }
    return false;
}

bool HasLoadedLegacySeivelunDInput8(const std::filesystem::path& modDir) {
    HMODULE hDInput8 = GetModuleHandleW(L"dinput8.dll");
    if (!hDInput8 || hDInput8 == g_selfModule) {
        return false;
    }

    wchar_t diPathBuf[MAX_PATH] = {};
    const DWORD diLen = GetModuleFileNameW(hDInput8, diPathBuf, MAX_PATH);
    if (diLen == 0 || diLen >= MAX_PATH) {
        return false;
    }

    const std::filesystem::path diPath(diPathBuf);
    const std::filesystem::path expectedLocal = modDir / L"dinput8.dll";
    if (_wcsicmp(diPath.c_str(), expectedLocal.c_str()) != 0) {
        return false;
    }

    // Only flag Seivelun's own legacy dinput8.dll (<= v1.4.0); never flag third-party dinput8.dll mods.
    return FileContainsAsciiMarker(diPath, "Seivelun Framework (Seivelun-p5s)");
}

bool AcquireSingleInstanceGuard() {
    const std::wstring mutexName = L"Local\\Seivelun_P5S_SingleInstance_" + std::to_wstring(GetCurrentProcessId());
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (!hMutex) {
        return true;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return false;
    }
    g_instanceMutex = hMutex;
    return true;
}

DWORD WINAPI ModInitThread(LPVOID) {
    const auto modDir = GetModuleDirectory(g_selfModule);

#ifdef P5SMOD_AS_PROXY
    // Always initialize XInput proxy forwarding first so controller input works even if duplicate guard triggers.
    const bool proxyOk = p5s::proxy::InitializeXInputProxy();
#endif

    if (!AcquireSingleInstanceGuard()) {
        OutputDebugStringA("[Seivelun] Another Seivelun instance is already active in this process; skipping duplicate init.\n");
        return 0;
    }

    if (HasLoadedLegacySeivelunDInput8(modDir)) {
        OutputDebugStringA("[Seivelun] Legacy Seivelun dinput8.dll detected alongside xinput1_3.dll; skipping duplicate init.\n");
        MessageBoxW(
            nullptr,
            L"检测到游戏目录中残留旧版 Seivelun 的 dinput8.dll。\n\n"
            L"新版 Seivelun 已改用 xinput1_3.dll 作为入口，以避免与其他 MOD 冲突。\n"
            L"请删除游戏根目录下的旧版 dinput8.dll 后重启游戏。\n\n"
            L"(本次已自动跳过重复初始化以防崩溃)",
            L"Seivelun Framework - 检测到旧版残留文件",
            MB_OK | MB_ICONWARNING | MB_TOPMOST);
        return 0;
    }

    p5s::core::ConfigManager::Load(modDir);

    const auto& cfg = p5s::core::ConfigManager::Get();
    p5s::core::Logger::Initialize(p5s::core::ConfigManager::GetLogPath(), cfg.enableLogging);
    g_coreInitialized.store(true);

    p5s::core::LogInfo("============================================================");
    p5s::core::LogInfo("Seivelun Framework (Seivelun-p5s) v%s initializing...", SEIVELUN_VERSION);
    p5s::core::LogInfo("Module directory: %s | Data directory: %s",
                       modDir.string().c_str(),
                       p5s::core::ConfigManager::GetDataDir().string().c_str());

#ifdef P5SMOD_AS_PROXY
    if (!proxyOk) {
        p5s::core::LogError("Failed to load real System32\\xinput1_3.dll!");
    } else if (p5s::proxy::IsChainDllLoaded()) {
        p5s::core::LogInfo("Loaded as standalone xinput1_3.dll proxy (chained: %s).",
                           p5s::proxy::GetChainDllPathUtf8().c_str());
    } else {
        p5s::core::LogInfo("Loaded as standalone xinput1_3.dll proxy (System32 fallback; rename other xinput1_3.dll mods to xinput1_3_chain.dll to coexist).");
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
    if (g_coreInitialized.exchange(false)) {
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
    }
    if (g_instanceMutex) {
        CloseHandle(g_instanceMutex);
        g_instanceMutex = nullptr;
    }
#ifdef P5SMOD_AS_PROXY
    p5s::proxy::ShutdownXInputProxy();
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
