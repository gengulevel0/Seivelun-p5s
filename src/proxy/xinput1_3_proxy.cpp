#include "proxy/xinput1_3_proxy.hpp"

#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>

namespace {

HMODULE g_sysXInput = nullptr;
HMODULE g_chainXInput = nullptr;
std::wstring g_chainDllPath;
std::once_flag g_initOnce;

using FnXInputGetState                  = DWORD(WINAPI*)(DWORD, void*);
using FnXInputSetState                  = DWORD(WINAPI*)(DWORD, void*);
using FnXInputGetCapabilities           = DWORD(WINAPI*)(DWORD, DWORD, void*);
using FnXInputEnable                    = void(WINAPI*)(BOOL);
using FnXInputGetDSoundAudioDeviceGuids = DWORD(WINAPI*)(DWORD, GUID*, GUID*);
using FnXInputGetBatteryInformation     = DWORD(WINAPI*)(DWORD, BYTE, void*);
using FnXInputGetKeystroke              = DWORD(WINAPI*)(DWORD, DWORD, void*);
using FnXInputGetStateEx                = DWORD(WINAPI*)(DWORD, void*);
using FnXInputWaitForGuideButton        = DWORD(WINAPI*)(DWORD, DWORD, void*);
using FnXInputCancelGuideButtonWait     = DWORD(WINAPI*)(DWORD);
using FnXInputPowerOffController        = DWORD(WINAPI*)(DWORD);

FnXInputGetState                  g_XInputGetState                  = nullptr;
FnXInputSetState                  g_XInputSetState                  = nullptr;
FnXInputGetCapabilities           g_XInputGetCapabilities           = nullptr;
FnXInputEnable                    g_XInputEnable                    = nullptr;
FnXInputGetDSoundAudioDeviceGuids g_XInputGetDSoundAudioDeviceGuids = nullptr;
FnXInputGetBatteryInformation     g_XInputGetBatteryInformation     = nullptr;
FnXInputGetKeystroke              g_XInputGetKeystroke              = nullptr;
FnXInputGetStateEx                g_XInputGetStateEx                = nullptr;
FnXInputWaitForGuideButton        g_XInputWaitForGuideButton        = nullptr;
FnXInputCancelGuideButtonWait     g_XInputCancelGuideButtonWait     = nullptr;
FnXInputPowerOffController        g_XInputPowerOffController        = nullptr;

template <typename T>
T ResolveExport(HMODULE mod, const char* name, WORD ordinal) {
    if (!mod) {
        return nullptr;
    }
    if (name) {
        if (FARPROC proc = GetProcAddress(mod, name)) {
            return reinterpret_cast<T>(proc);
        }
    }
    if (ordinal != 0) {
        if (FARPROC proc = GetProcAddress(mod, MAKEINTRESOURCEA(ordinal))) {
            return reinterpret_cast<T>(proc);
        }
    }
    return nullptr;
}

template <typename T>
T ResolveWithFallback(HMODULE primary, HMODULE fallback, const char* name, WORD ordinal) {
    if (auto fn = ResolveExport<T>(primary, name, ordinal)) {
        return fn;
    }
    return ResolveExport<T>(fallback, name, ordinal);
}

bool FileExistsRegular(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void TryLoadChainedProxy() {
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&TryLoadChainedProxy),
            &selfMod) || !selfMod) {
        return;
    }

    wchar_t selfPathBuf[MAX_PATH] = {};
    const DWORD selfLen = GetModuleFileNameW(selfMod, selfPathBuf, MAX_PATH);
    if (selfLen == 0 || selfLen >= MAX_PATH) {
        return;
    }

    const std::filesystem::path selfPath(selfPathBuf);
    const std::filesystem::path selfDir = selfPath.parent_path();

    const std::filesystem::path candidates[] = {
        selfDir / L"xinput1_3_chain.dll",
        selfDir / L"Seivelun" / L"xinput1_3_chain.dll",
    };

    for (const auto& candidate : candidates) {
        const std::wstring candStr = candidate.wstring();
        if (!FileExistsRegular(candStr)) {
            continue;
        }
        if (_wcsicmp(candStr.c_str(), selfPathBuf) == 0) {
            continue;
        }
        HMODULE mod = LoadLibraryW(candStr.c_str());
        if (!mod) {
            continue;
        }
        if (mod == selfMod) {
            FreeLibrary(mod);
            continue;
        }
        g_chainXInput = mod;
        g_chainDllPath = candStr;
        break;
    }
}

void EnsureLoaded() {
    std::call_once(g_initOnce, []() {
        wchar_t sysDir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            const std::wstring x13Path = std::wstring(sysDir) + L"\\xinput1_3.dll";
            g_sysXInput = LoadLibraryW(x13Path.c_str());
            if (!g_sysXInput) {
                const std::wstring x14Path = std::wstring(sysDir) + L"\\xinput1_4.dll";
                g_sysXInput = LoadLibraryW(x14Path.c_str());
            }
        }

        // Optional chain-loading for custom XInput wrappers (e.g. x360ce)
        TryLoadChainedProxy();

        g_XInputGetState                  = ResolveWithFallback<FnXInputGetState>(g_chainXInput, g_sysXInput, "XInputGetState", 2);
        g_XInputSetState                  = ResolveWithFallback<FnXInputSetState>(g_chainXInput, g_sysXInput, "XInputSetState", 3);
        g_XInputGetCapabilities           = ResolveWithFallback<FnXInputGetCapabilities>(g_chainXInput, g_sysXInput, "XInputGetCapabilities", 4);
        g_XInputEnable                    = ResolveWithFallback<FnXInputEnable>(g_chainXInput, g_sysXInput, "XInputEnable", 5);
        g_XInputGetDSoundAudioDeviceGuids = ResolveWithFallback<FnXInputGetDSoundAudioDeviceGuids>(g_chainXInput, g_sysXInput, "XInputGetDSoundAudioDeviceGuids", 6);
        g_XInputGetBatteryInformation     = ResolveWithFallback<FnXInputGetBatteryInformation>(g_chainXInput, g_sysXInput, "XInputGetBatteryInformation", 7);
        g_XInputGetKeystroke              = ResolveWithFallback<FnXInputGetKeystroke>(g_chainXInput, g_sysXInput, "XInputGetKeystroke", 8);
        g_XInputGetStateEx                = ResolveWithFallback<FnXInputGetStateEx>(g_chainXInput, g_sysXInput, nullptr, 100);
        g_XInputWaitForGuideButton        = ResolveWithFallback<FnXInputWaitForGuideButton>(g_chainXInput, g_sysXInput, nullptr, 101);
        g_XInputCancelGuideButtonWait     = ResolveWithFallback<FnXInputCancelGuideButtonWait>(g_chainXInput, g_sysXInput, nullptr, 102);
        g_XInputPowerOffController        = ResolveWithFallback<FnXInputPowerOffController>(g_chainXInput, g_sysXInput, nullptr, 103);
    });
}

} // namespace

namespace p5s::proxy {

bool InitializeXInputProxy() {
    EnsureLoaded();
    return g_chainXInput != nullptr || g_sysXInput != nullptr;
}

void ShutdownXInputProxy() {
    if (g_chainXInput) {
        FreeLibrary(g_chainXInput);
        g_chainXInput = nullptr;
    }
    if (g_sysXInput) {
        FreeLibrary(g_sysXInput);
        g_sysXInput = nullptr;
    }
    g_chainDllPath.clear();
}

bool IsChainDllLoaded() {
    return g_chainXInput != nullptr;
}

std::string GetChainDllPathUtf8() {
    if (g_chainDllPath.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, g_chainDllPath.c_str(), static_cast<int>(g_chainDllPath.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, g_chainDllPath.c_str(), static_cast<int>(g_chainDllPath.size()),
        out.data(), needed, nullptr, nullptr);
    return out;
}

} // namespace p5s::proxy

extern "C" {

BOOL WINAPI Proxy_XInputDllMain(HINSTANCE, DWORD, LPVOID) {
    return TRUE;
}

DWORD WINAPI Proxy_XInputGetState(DWORD dwUserIndex, void* pState) {
    EnsureLoaded();
    if (!g_XInputGetState) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputGetState(dwUserIndex, pState);
}

DWORD WINAPI Proxy_XInputSetState(DWORD dwUserIndex, void* pVibration) {
    EnsureLoaded();
    if (!g_XInputSetState) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputSetState(dwUserIndex, pVibration);
}

DWORD WINAPI Proxy_XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags, void* pCapabilities) {
    EnsureLoaded();
    if (!g_XInputGetCapabilities) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputGetCapabilities(dwUserIndex, dwFlags, pCapabilities);
}

void WINAPI Proxy_XInputEnable(BOOL enable) {
    EnsureLoaded();
    if (g_XInputEnable) {
        g_XInputEnable(enable);
    }
}

DWORD WINAPI Proxy_XInputGetDSoundAudioDeviceGuids(
    DWORD dwUserIndex,
    GUID* pDSoundRenderGuid,
    GUID* pDSoundCaptureGuid) {
    EnsureLoaded();
    if (!g_XInputGetDSoundAudioDeviceGuids) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputGetDSoundAudioDeviceGuids(dwUserIndex, pDSoundRenderGuid, pDSoundCaptureGuid);
}

DWORD WINAPI Proxy_XInputGetBatteryInformation(
    DWORD dwUserIndex,
    BYTE devType,
    void* pBatteryInformation) {
    EnsureLoaded();
    if (!g_XInputGetBatteryInformation) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputGetBatteryInformation(dwUserIndex, devType, pBatteryInformation);
}

DWORD WINAPI Proxy_XInputGetKeystroke(DWORD dwUserIndex, DWORD dwReserved, void* pKeystroke) {
    EnsureLoaded();
    if (!g_XInputGetKeystroke) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputGetKeystroke(dwUserIndex, dwReserved, pKeystroke);
}

DWORD WINAPI Proxy_XInputGetStateEx(DWORD dwUserIndex, void* pState) {
    EnsureLoaded();
    if (!g_XInputGetStateEx) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputGetStateEx(dwUserIndex, pState);
}

DWORD WINAPI Proxy_XInputWaitForGuideButton(DWORD dwUserIndex, DWORD dwFlag, void* pVoid) {
    EnsureLoaded();
    if (!g_XInputWaitForGuideButton) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputWaitForGuideButton(dwUserIndex, dwFlag, pVoid);
}

DWORD WINAPI Proxy_XInputCancelGuideButtonWait(DWORD dwUserIndex) {
    EnsureLoaded();
    if (!g_XInputCancelGuideButtonWait) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputCancelGuideButtonWait(dwUserIndex);
}

DWORD WINAPI Proxy_XInputPowerOffController(DWORD dwUserIndex) {
    EnsureLoaded();
    if (!g_XInputPowerOffController) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return g_XInputPowerOffController(dwUserIndex);
}

} // extern "C"
