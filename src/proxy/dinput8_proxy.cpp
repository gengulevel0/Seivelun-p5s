#include "proxy/dinput8_proxy.hpp"

#include <unknwn.h>
#include <mutex>
#include <string>

namespace {

HMODULE g_realDInput8 = nullptr;
std::once_flag g_initOnce;

using FnDirectInput8Create  = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using FnDllCanUnloadNow     = HRESULT(WINAPI*)();
using FnDllGetClassObject   = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using FnDllRegisterServer   = HRESULT(WINAPI*)();
using FnDllUnregisterServer = HRESULT(WINAPI*)();
using FnGetdfDIJoystick     = const void*(WINAPI*)();

FnDirectInput8Create  g_DirectInput8Create  = nullptr;
FnDllCanUnloadNow     g_DllCanUnloadNow     = nullptr;
FnDllGetClassObject   g_DllGetClassObject   = nullptr;
FnDllRegisterServer   g_DllRegisterServer   = nullptr;
FnDllUnregisterServer g_DllUnregisterServer = nullptr;
FnGetdfDIJoystick     g_GetdfDIJoystick     = nullptr;

void EnsureLoaded() {
    std::call_once(g_initOnce, []() {
        wchar_t sysDir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return;
        }

        std::wstring fullPath = std::wstring(sysDir) + L"\\dinput8.dll";
        g_realDInput8 = LoadLibraryW(fullPath.c_str());
        if (!g_realDInput8) {
            return;
        }

        g_DirectInput8Create  = reinterpret_cast<FnDirectInput8Create>(GetProcAddress(g_realDInput8, "DirectInput8Create"));
        g_DllCanUnloadNow     = reinterpret_cast<FnDllCanUnloadNow>(GetProcAddress(g_realDInput8, "DllCanUnloadNow"));
        g_DllGetClassObject   = reinterpret_cast<FnDllGetClassObject>(GetProcAddress(g_realDInput8, "DllGetClassObject"));
        g_DllRegisterServer   = reinterpret_cast<FnDllRegisterServer>(GetProcAddress(g_realDInput8, "DllRegisterServer"));
        g_DllUnregisterServer = reinterpret_cast<FnDllUnregisterServer>(GetProcAddress(g_realDInput8, "DllUnregisterServer"));
        g_GetdfDIJoystick     = reinterpret_cast<FnGetdfDIJoystick>(GetProcAddress(g_realDInput8, "GetdfDIJoystick"));
    });
}

} // namespace

namespace p5s::proxy {

bool InitializeDInput8Proxy() {
    EnsureLoaded();
    return g_realDInput8 != nullptr;
}

void ShutdownDInput8Proxy() {
    if (g_realDInput8) {
        FreeLibrary(g_realDInput8);
        g_realDInput8 = nullptr;
    }
}

} // namespace p5s::proxy

extern "C" {

HRESULT WINAPI Proxy_DirectInput8Create(
    HINSTANCE hinst,
    DWORD dwVersion,
    REFIID riidltf,
    LPVOID* ppvOut,
    LPUNKNOWN punkOuter) {
    EnsureLoaded();
    if (!g_DirectInput8Create) {
        return E_FAIL;
    }
    return g_DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

HRESULT WINAPI Proxy_DllCanUnloadNow() {
    EnsureLoaded();
    if (!g_DllCanUnloadNow) {
        return S_FALSE;
    }
    return g_DllCanUnloadNow();
}

HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    EnsureLoaded();
    if (!g_DllGetClassObject) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    return g_DllGetClassObject(rclsid, riid, ppv);
}

HRESULT WINAPI Proxy_DllRegisterServer() {
    EnsureLoaded();
    if (!g_DllRegisterServer) {
        return E_FAIL;
    }
    return g_DllRegisterServer();
}

HRESULT WINAPI Proxy_DllUnregisterServer() {
    EnsureLoaded();
    if (!g_DllUnregisterServer) {
        return E_FAIL;
    }
    return g_DllUnregisterServer();
}

const void* WINAPI Proxy_GetdfDIJoystick() {
    EnsureLoaded();
    if (!g_GetdfDIJoystick) {
        return nullptr;
    }
    return reinterpret_cast<const void*>(g_GetdfDIJoystick());
}

} // extern "C"
