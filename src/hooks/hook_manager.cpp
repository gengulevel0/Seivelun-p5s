#include "hooks/hook_manager.hpp"
#include "core/logger.hpp"

#include <MinHook.h>

namespace p5s::hooks {

namespace {
bool g_initialized = false;
}

bool HookManager::Initialize() {
    if (g_initialized) {
        return true;
    }
    const MH_STATUS status = MH_Initialize();
    if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
        core::LogError("[HookManager] MH_Initialize failed: %d", static_cast<int>(status));
        return false;
    }
    g_initialized = true;
    core::LogInfo("[HookManager] MinHook initialized.");
    return true;
}

void HookManager::Shutdown() {
    if (!g_initialized) {
        return;
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_initialized = false;
    core::LogInfo("[HookManager] MinHook shut down.");
}

bool HookManager::CreateAndEnable(void* target, void* detour, void** original, std::string_view name) {
    if (!g_initialized && !Initialize()) {
        return false;
    }
    MH_STATUS status = MH_CreateHook(target, detour, original);
    if (status != MH_OK) {
        core::LogError("[HookManager] MH_CreateHook failed for %.*s (status=%d)", static_cast<int>(name.size()), name.data(), static_cast<int>(status));
        return false;
    }
    status = MH_EnableHook(target);
    if (status != MH_OK) {
        core::LogError("[HookManager] MH_EnableHook failed for %.*s (status=%d)", static_cast<int>(name.size()), name.data(), static_cast<int>(status));
        return false;
    }
    core::LogInfo("[HookManager] Hooked %.*s @ 0x%p", static_cast<int>(name.size()), name.data(), target);
    return true;
}

bool HookManager::DisableAndRemove(void* target, std::string_view name) {
    if (!g_initialized || !target) {
        return false;
    }
    MH_DisableHook(target);
    const MH_STATUS status = MH_RemoveHook(target);
    if (status != MH_OK) {
        core::LogWarn("[HookManager] MH_RemoveHook warning for %.*s (status=%d)", static_cast<int>(name.size()), name.data(), static_cast<int>(status));
        return false;
    }
    return true;
}

} // namespace p5s::hooks
