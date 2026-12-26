#include "hooks/d3d11_hook.hpp"
#include "hooks/d3d11_pipeline_tracer.hpp"
#include "hooks/fps_unlocker.hpp"
#include "hooks/hook_manager.hpp"
#include "hooks/p5s_display_features.hpp"
#include "hooks/p5s_render_scale.hpp"
#include "mods/plugin_manager.hpp"
#include "mods/texture_override.hpp"
#include "upscaler/p5s_upscale_pipeline.hpp"
#include "ui/overlay.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <psapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace p5s::hooks {

namespace {

thread_local bool g_inPresentDetour = false;

using FnPresent = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
FnPresent g_origPresentAlt = nullptr;

// --- Input-blocking hooks (freeze game mouse movement & clicks while Seivelun menu is open) ---
using FnSetCursorPos     = BOOL(WINAPI*)(int, int);
using FnClipCursor       = BOOL(WINAPI*)(const RECT*);
using FnGetCursorPos     = BOOL(WINAPI*)(LPPOINT);
using FnGetRawInputData  = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using FnDIGetDeviceState = HRESULT(WINAPI*)(void*, DWORD, LPVOID);
using FnDIGetDeviceData  = HRESULT(WINAPI*)(void*, DWORD, void*, LPDWORD, DWORD);

FnSetCursorPos     g_origSetCursorPos     = nullptr;
FnClipCursor       g_origClipCursor       = nullptr;
FnGetCursorPos     g_origGetCursorPos     = nullptr;
FnGetRawInputData  g_origGetRawInputData  = nullptr;
FnDIGetDeviceState g_origDIGetDeviceState = nullptr;
FnDIGetDeviceData  g_origDIGetDeviceData  = nullptr;

void* g_setCursorPosTarget     = nullptr;
void* g_clipCursorTarget       = nullptr;
void* g_getCursorPosTarget     = nullptr;
void* g_getRawInputDataTarget  = nullptr;
void* g_diGetDeviceStateTarget = nullptr;
void* g_diGetDeviceDataTarget  = nullptr;
HMODULE g_sysDInput8Mod        = nullptr;

std::atomic<LONG> g_frozenCursorX{0};
std::atomic<LONG> g_frozenCursorY{0};

BOOL WINAPI DetourSetCursorPos(int x, int y) {
    if (ui::Overlay::Get().IsVisible() && !ui::Overlay::IsInsideImGuiCall()) {
        return TRUE;
    }
    return g_origSetCursorPos ? g_origSetCursorPos(x, y) : TRUE;
}

BOOL WINAPI DetourClipCursor(const RECT* lpRect) {
    if (ui::Overlay::Get().IsVisible() && !ui::Overlay::IsInsideImGuiCall()) {
        return g_origClipCursor ? g_origClipCursor(nullptr) : TRUE;
    }
    return g_origClipCursor ? g_origClipCursor(lpRect) : TRUE;
}

BOOL WINAPI DetourGetCursorPos(LPPOINT lpPoint) {
    if (lpPoint && ui::Overlay::Get().IsVisible() && !ui::Overlay::IsInsideImGuiCall()) {
        lpPoint->x = g_frozenCursorX.load(std::memory_order_relaxed);
        lpPoint->y = g_frozenCursorY.load(std::memory_order_relaxed);
        return TRUE;
    }
    return g_origGetCursorPos ? g_origGetCursorPos(lpPoint) : FALSE;
}

UINT WINAPI DetourGetRawInputData(HRAWINPUT hRawInput, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader) {
    const UINT res = g_origGetRawInputData
        ? g_origGetRawInputData(hRawInput, uiCommand, pData, pcbSize, cbSizeHeader)
        : static_cast<UINT>(-1);
    if (res != static_cast<UINT>(-1) && pData != nullptr && uiCommand == RID_INPUT &&
        ui::Overlay::Get().IsVisible()) {
        auto* raw = reinterpret_cast<RAWINPUT*>(pData);
        if (raw->header.dwType == RIM_TYPEMOUSE) {
            std::memset(&raw->data.mouse, 0, sizeof(raw->data.mouse));
        }
    }
    return res;
}

HRESULT WINAPI DetourDIGetDeviceState(void* self, DWORD cbData, LPVOID lpvData) {
    if (ui::Overlay::Get().IsVisible() && lpvData) {
        // DIMOUSESTATE (16 bytes) or DIMOUSESTATE2 (20 bytes): always block mouse while menu is open.
        // Keyboard (256 bytes): block when ImGui wants text/keyboard input.
        if (cbData == 16u || cbData == 20u || (cbData == 256u && ui::Overlay::WantsKeyboardCapture())) {
            std::memset(lpvData, 0, cbData);
            return S_OK;
        }
    }
    return g_origDIGetDeviceState ? g_origDIGetDeviceState(self, cbData, lpvData) : S_OK;
}

HRESULT WINAPI DetourDIGetDeviceData(void* self, DWORD cbObjectData, void* rgdod, LPDWORD pdwInOut, DWORD dwFlags) {
    if (ui::Overlay::Get().IsVisible()) {
        if (pdwInOut) {
            *pdwInOut = 0;
        }
        return S_OK;
    }
    return g_origDIGetDeviceData ? g_origDIGetDeviceData(self, cbObjectData, rgdod, pdwInOut, dwFlags) : S_OK;
}

std::string DescribeAddressModule(void* addr) {
    if (!addr) return "<null>";
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr),
            &hMod) || !hMod) {
        return "<unknown>";
    }
    char buf[MAX_PATH] = {};
    GetModuleFileNameA(hMod, buf, MAX_PATH);
    const char* slash = std::strrchr(buf, '\\');
    const uintptr_t offset = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(hMod);
    char out[256];
    std::snprintf(out, sizeof(out), "%s+0x%llX", slash ? (slash + 1) : buf, static_cast<unsigned long long>(offset));
    return out;
}

} // namespace

D3D11Hook& D3D11Hook::Get() {
    static D3D11Hook instance;
    return instance;
}

bool D3D11Hook::Initialize() {
    if (m_hooksInstalled) {
        return true;
    }

    // 1. Hook IDXGIFactory::CreateSwapChain & IDXGIFactory2::CreateSwapChainForHwnd
    ComPtr<IDXGIFactory1> dummyFactory1;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(dummyFactory1.GetAddressOf()))) && dummyFactory1) {
        auto** facVtable = *reinterpret_cast<void***>(dummyFactory1.Get());
        m_createSwapChainTarget = facVtable[10]; // IDXGIFactory::CreateSwapChain
        core::LogInfo("[D3D11Hook] IDXGIFactory::CreateSwapChain @ %s", DescribeAddressModule(m_createSwapChainTarget).c_str());
        HookManager::CreateAndEnable(
            m_createSwapChainTarget,
            reinterpret_cast<void*>(&DetourCreateSwapChain),
            reinterpret_cast<void**>(&m_origCreateSwapChain),
            "IDXGIFactory::CreateSwapChain"
        );

        ComPtr<IDXGIFactory2> dummyFactory2;
        if (SUCCEEDED(dummyFactory1.As(&dummyFactory2)) && dummyFactory2) {
            auto** fac2Vtable = *reinterpret_cast<void***>(dummyFactory2.Get());
            m_createSwapChainForHwndTarget = fac2Vtable[15]; // IDXGIFactory2::CreateSwapChainForHwnd
            core::LogInfo("[D3D11Hook] IDXGIFactory2::CreateSwapChainForHwnd @ %s", DescribeAddressModule(m_createSwapChainForHwndTarget).c_str());
            HookManager::CreateAndEnable(
                m_createSwapChainForHwndTarget,
                reinterpret_cast<void*>(&DetourCreateSwapChainForHwnd),
                reinterpret_cast<void**>(&m_origCreateSwapChainForHwnd),
                "IDXGIFactory2::CreateSwapChainForHwnd"
            );
        }
    }

    // 2. Create a hidden dummy window + D3D11 device & swapchain to locate IDXGISwapChain vtable cleanly
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SeivelunDummyD3D11Window";

    RegisterClassExW(&wc);
    HWND dummyHwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"SeivelunDummy",
        WS_OVERLAPPEDWINDOW,
        0, 0, 100, 100,
        nullptr, nullptr, wc.hInstance, nullptr
    );
    if (!dummyHwnd) {
        core::LogError("[D3D11Hook] Failed to create dummy window.");
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    ComPtr<IDXGISwapChain> dummySwapChain;
    ComPtr<ID3D11Device> dummyDevice;
    ComPtr<ID3D11DeviceContext> dummyContext;

    const HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        &featureLevel,
        1,
        D3D11_SDK_VERSION,
        &sd,
        dummySwapChain.GetAddressOf(),
        dummyDevice.GetAddressOf(),
        nullptr,
        dummyContext.GetAddressOf()
    );

    if (FAILED(hr) || !dummySwapChain) {
        core::LogError("[D3D11Hook] D3D11CreateDeviceAndSwapChain failed (hr=0x%08X).", static_cast<unsigned int>(hr));
        DestroyWindow(dummyHwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    HookSwapChainInstance(dummySwapChain.Get(), "DummySwapChain");
    p5s::mods::TextureOverrideEngine::Get().InstallHooks(dummyDevice.Get(), dummyContext.Get());

    dummySwapChain.Reset();
    dummyContext.Reset();
    dummyDevice.Reset();
    DestroyWindow(dummyHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    m_hooksInstalled = (m_presentTarget != nullptr);
    InstallInputBlockHooks();
    return m_hooksInstalled;
}

void D3D11Hook::InstallInputBlockHooks() {
    if (HMODULE hUser32 = GetModuleHandleW(L"user32.dll")) {
        auto hookWin32 = [&](const char* name, void* detour, void** orig, void*& slot) {
            if (slot) return;
            void* fn = reinterpret_cast<void*>(GetProcAddress(hUser32, name));
            if (fn && HookManager::CreateAndEnable(fn, detour, orig, name)) {
                slot = fn;
            }
        };
        hookWin32("SetCursorPos",    reinterpret_cast<void*>(&DetourSetCursorPos),    reinterpret_cast<void**>(&g_origSetCursorPos),    g_setCursorPosTarget);
        hookWin32("ClipCursor",      reinterpret_cast<void*>(&DetourClipCursor),      reinterpret_cast<void**>(&g_origClipCursor),      g_clipCursorTarget);
        hookWin32("GetCursorPos",    reinterpret_cast<void*>(&DetourGetCursorPos),    reinterpret_cast<void**>(&g_origGetCursorPos),    g_getCursorPosTarget);
        hookWin32("GetRawInputData", reinterpret_cast<void*>(&DetourGetRawInputData), reinterpret_cast<void**>(&g_origGetRawInputData), g_getRawInputDataTarget);
    }

    // Hook DirectInput8 mouse device GetDeviceState (vtable[9]) & GetDeviceData (vtable[10]) via System32\dinput8.dll
    if (!g_diGetDeviceStateTarget) {
        wchar_t sysDir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::wstring path = std::wstring(sysDir) + L"\\dinput8.dll";
            g_sysDInput8Mod = LoadLibraryW(path.c_str());
            if (g_sysDInput8Mod) {
                using FnDiCreate = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
                auto fnCreate = reinterpret_cast<FnDiCreate>(GetProcAddress(g_sysDInput8Mod, "DirectInput8Create"));
                // IID_IDirectInput8W = {BF798031-483A-4DA2-AA99-5D64ED369700}
                // GUID_SysMouse      = {6F1D2B60-D5A0-11CF-BFC7-444553540000}
                static constexpr GUID kIidDirectInput8W = { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
                static constexpr GUID kGuidSysMouse     = { 0x6F1D2B60, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
                if (fnCreate) {
                    IUnknown* di8 = nullptr;
                    if (SUCCEEDED(fnCreate(GetModuleHandleW(nullptr), 0x0800, kIidDirectInput8W, reinterpret_cast<void**>(&di8), nullptr)) && di8) {
                        auto** diVtbl = *reinterpret_cast<void***>(di8);
                        using FnCreateDevice = HRESULT(WINAPI*)(IUnknown*, REFGUID, IUnknown**, LPUNKNOWN);
                        auto fnCreateDev = reinterpret_cast<FnCreateDevice>(diVtbl[3]);
                        IUnknown* mouseDev = nullptr;
                        if (fnCreateDev && SUCCEEDED(fnCreateDev(di8, kGuidSysMouse, &mouseDev, nullptr)) && mouseDev) {
                            auto** devVtbl = *reinterpret_cast<void***>(mouseDev);
                            void* fnState = devVtbl[9];
                            void* fnData  = devVtbl[10];
                            if (fnState && HookManager::CreateAndEnable(fnState, reinterpret_cast<void*>(&DetourDIGetDeviceState), reinterpret_cast<void**>(&g_origDIGetDeviceState), "IDirectInputDevice8::GetDeviceState")) {
                                g_diGetDeviceStateTarget = fnState;
                            }
                            if (fnData && HookManager::CreateAndEnable(fnData, reinterpret_cast<void*>(&DetourDIGetDeviceData), reinterpret_cast<void**>(&g_origDIGetDeviceData), "IDirectInputDevice8::GetDeviceData")) {
                                g_diGetDeviceDataTarget = fnData;
                            }
                            mouseDev->Release();
                        }
                        di8->Release();
                    }
                }
            }
        }
    }
    core::LogInfo("[D3D11Hook] Input-block hooks armed (Win32Cursor=%s, RawInput=%s, DirectInput8=%s).",
                  (g_setCursorPosTarget && g_clipCursorTarget && g_getCursorPosTarget) ? "OK" : "Partial",
                  g_getRawInputDataTarget ? "OK" : "No",
                  g_diGetDeviceStateTarget ? "OK" : "No");
}

void D3D11Hook::RemoveInputBlockHooks() {
    auto unhook = [](void*& target, const char* name) {
        if (target) {
            HookManager::DisableAndRemove(target, name);
            target = nullptr;
        }
    };
    unhook(g_diGetDeviceDataTarget,  "IDirectInputDevice8::GetDeviceData");
    unhook(g_diGetDeviceStateTarget, "IDirectInputDevice8::GetDeviceState");
    unhook(g_getRawInputDataTarget,  "GetRawInputData");
    unhook(g_getCursorPosTarget,     "GetCursorPos");
    unhook(g_clipCursorTarget,       "ClipCursor");
    unhook(g_setCursorPosTarget,     "SetCursorPos");
    if (g_sysDInput8Mod) {
        FreeLibrary(g_sysDInput8Mod);
        g_sysDInput8Mod = nullptr;
    }
}

void D3D11Hook::OnOverlayVisibilityChanged(bool visible) {
    if (visible) {
        POINT pt{};
        if (g_origGetCursorPos) {
            g_origGetCursorPos(&pt);
        } else {
            GetCursorPos(&pt);
        }
        g_frozenCursorX.store(pt.x, std::memory_order_relaxed);
        g_frozenCursorY.store(pt.y, std::memory_order_relaxed);
        if (g_origClipCursor) {
            g_origClipCursor(nullptr);
        } else {
            ClipCursor(nullptr);
        }
    }
}

void D3D11Hook::HookSwapChainInstance(IDXGISwapChain* swapChain, const char* originTag) {
    if (!swapChain) return;
    std::lock_guard<std::mutex> lock(m_hookMutex);

    auto** vtable = *reinterpret_cast<void***>(swapChain);
    void* presentFn = vtable[8];
    void* resizeFn = vtable[13];

    void* present1Fn = nullptr;
    ComPtr<IDXGISwapChain1> sc1;
    if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(sc1.GetAddressOf()))) && sc1) {
        auto** vtable1 = *reinterpret_cast<void***>(sc1.Get());
        present1Fn = vtable1[22];
    }

    core::LogInfo(
        "[D3D11Hook] Inspect %s (0x%p) -> Present=%s | Present1=%s | Resize=%s",
        originTag,
        swapChain,
        DescribeAddressModule(presentFn).c_str(),
        DescribeAddressModule(present1Fn).c_str(),
        DescribeAddressModule(resizeFn).c_str()
    );

    if (presentFn && m_hookedTargets.insert(presentFn).second) {
        if (!m_presentTarget) {
            m_presentTarget = presentFn;
            HookManager::CreateAndEnable(
                presentFn,
                reinterpret_cast<void*>(&DetourPresent),
                reinterpret_cast<void**>(&m_origPresent),
                "IDXGISwapChain::Present"
            );
        } else if (!g_origPresentAlt) {
            core::LogWarn("[D3D11Hook] Discovered ALTERNATE Present vtable entry @ %s! Hooking...", DescribeAddressModule(presentFn).c_str());
            HookManager::CreateAndEnable(
                presentFn,
                reinterpret_cast<void*>(&DetourPresentAlt),
                reinterpret_cast<void**>(&g_origPresentAlt),
                "IDXGISwapChain::Present(Alt)"
            );
        }
    }

    if (present1Fn && present1Fn != presentFn && m_hookedTargets.insert(present1Fn).second) {
        if (!m_present1Target) {
            m_present1Target = present1Fn;
            HookManager::CreateAndEnable(
                present1Fn,
                reinterpret_cast<void*>(&DetourPresent1),
                reinterpret_cast<void**>(&m_origPresent1),
                "IDXGISwapChain1::Present1"
            );
        }
    }

    if (resizeFn && m_hookedTargets.insert(resizeFn).second) {
        if (!m_resizeTarget) {
            m_resizeTarget = resizeFn;
            HookManager::CreateAndEnable(
                resizeFn,
                reinterpret_cast<void*>(&DetourResizeBuffers),
                reinterpret_cast<void**>(&m_origResizeBuffers),
                "IDXGISwapChain::ResizeBuffers"
            );
        }
    }
}

void D3D11Hook::Shutdown() {
    RemoveInputBlockHooks();
    if (m_hwnd && m_origWndProc) {
        SetWindowLongPtrW(m_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(m_origWndProc));
        m_origWndProc = nullptr;
    }

    upscaler::P5SUpscalePipeline::Get().Shutdown();
    P5SRenderScaleController::Get().Shutdown();
    D3D11PipelineTracer::Get().Shutdown();
    ui::Overlay::Get().Shutdown();
    ReleaseRenderTarget();

    if (m_context) {
        m_context->Release();
        m_context = nullptr;
    }
    if (m_device) {
        m_device->Release();
        m_device = nullptr;
    }

    if (m_createSwapChainTarget) {
        HookManager::DisableAndRemove(m_createSwapChainTarget, "IDXGIFactory::CreateSwapChain");
        m_createSwapChainTarget = nullptr;
    }
    if (m_createSwapChainForHwndTarget) {
        HookManager::DisableAndRemove(m_createSwapChainForHwndTarget, "IDXGIFactory2::CreateSwapChainForHwnd");
        m_createSwapChainForHwndTarget = nullptr;
    }
    if (m_presentTarget) {
        HookManager::DisableAndRemove(m_presentTarget, "IDXGISwapChain::Present");
        m_presentTarget = nullptr;
    }
    if (m_present1Target) {
        HookManager::DisableAndRemove(m_present1Target, "IDXGISwapChain1::Present1");
        m_present1Target = nullptr;
    }
    if (m_resizeTarget) {
        HookManager::DisableAndRemove(m_resizeTarget, "IDXGISwapChain::ResizeBuffers");
        m_resizeTarget = nullptr;
    }

    m_renderReady = false;
    m_hooksInstalled = false;
}

void D3D11Hook::LogWatchdogDiagnostics() {
    core::LogInfo("[Watchdog] +10s status: PresentFrames=%llu | RenderReady=%s | ActiveSwapChain=0x%p",
                  static_cast<unsigned long long>(m_presentFrames),
                  m_renderReady ? "Yes" : "No",
                  m_activeSwapChain);

    if (m_presentTarget) {
        uint8_t bytes[8] = {};
        if (core::memory::SafeReadBytes(reinterpret_cast<uintptr_t>(m_presentTarget), bytes, sizeof(bytes))) {
            core::LogInfo("[Watchdog] PresentTarget (%s) first 8 bytes: %02X %02X %02X %02X %02X %02X %02X %02X",
                          DescribeAddressModule(m_presentTarget).c_str(),
                          bytes[0], bytes[1], bytes[2], bytes[3],
                          bytes[4], bytes[5], bytes[6], bytes[7]);
        }
    }

    // List graphics/overlay modules currently loaded in game.exe
    HMODULE mods[512] = {};
    DWORD needed = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        const size_t count = std::min<size_t>(needed / sizeof(HMODULE), std::size(mods));
        for (size_t i = 0; i < count; ++i) {
            char name[MAX_PATH] = {};
            if (GetModuleBaseNameA(GetCurrentProcess(), mods[i], name, MAX_PATH) > 0) {
                std::string low = name;
                for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (low.find("dxgi") != std::string::npos ||
                    low.find("d3d") != std::string::npos ||
                    low.find("overlay") != std::string::npos ||
                    low.find("rtss") != std::string::npos ||
                    low.find("amd") != std::string::npos ||
                    low.find("ati") != std::string::npos ||
                    low.find("specialk") != std::string::npos ||
                    low.find("reshade") != std::string::npos ||
                    low.find("seivelun") != std::string::npos ||
                    low.find("p5s") != std::string::npos) {
                    core::LogInfo("[Watchdog] Loaded module: %s @ 0x%p", name, mods[i]);
                }
            }
        }
    }

    if (!m_autoDiagDone) {
        m_autoDiagDone = true;
        core::LogInfo("[Watchdog] Running automatic diagnostic scan from watchdog...");
        FpsUnlocker::Get().RunDiagnosticScan();
    }
}

HRESULT WINAPI D3D11Hook::DetourCreateSwapChain(
    IDXGIFactory* factory,
    IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** swapChain) {
    auto& self = D3D11Hook::Get();
    const HRESULT hr = self.m_origCreateSwapChain(factory, device, desc, swapChain);
    if (SUCCEEDED(hr) && swapChain && *swapChain) {
        core::LogInfo("[D3D11Hook] Game called IDXGIFactory::CreateSwapChain -> 0x%p (%ux%u, SwapEffect=%d, Windowed=%d)",
                      *swapChain,
                      desc ? desc->BufferDesc.Width : 0,
                      desc ? desc->BufferDesc.Height : 0,
                      desc ? static_cast<int>(desc->SwapEffect) : -1,
                      desc ? static_cast<int>(desc->Windowed) : -1);
        self.HookSwapChainInstance(*swapChain, "CreateSwapChain");
    }
    return hr;
}

HRESULT WINAPI D3D11Hook::DetourCreateSwapChainForHwnd(
    IDXGIFactory2* factory,
    IUnknown* device,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput,
    IDXGISwapChain1** swapChain) {
    auto& self = D3D11Hook::Get();
    const HRESULT hr = self.m_origCreateSwapChainForHwnd(
        factory, device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain
    );
    if (SUCCEEDED(hr) && swapChain && *swapChain) {
        core::LogInfo("[D3D11Hook] Game called IDXGIFactory2::CreateSwapChainForHwnd -> 0x%p (%ux%u, SwapEffect=%d)",
                      *swapChain,
                      desc ? desc->Width : 0,
                      desc ? desc->Height : 0,
                      desc ? static_cast<int>(desc->SwapEffect) : -1);
        self.HookSwapChainInstance(*swapChain, "CreateSwapChainForHwnd");
    }
    return hr;
}

bool D3D11Hook::InitializeFromSwapChain(IDXGISwapChain* swapChain) {
    if (m_renderReady) {
        RemoveInputBlockHooks();
    if (m_hwnd && m_origWndProc) {
            SetWindowLongPtrW(m_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(m_origWndProc));
            m_origWndProc = nullptr;
        }
        ui::Overlay::Get().Shutdown();
        ReleaseRenderTarget();
        if (m_context) { m_context->Release(); m_context = nullptr; }
        if (m_device) { m_device->Release(); m_device = nullptr; }
        m_renderReady = false;
    }

    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&m_device))) || !m_device) {
        core::LogError("[D3D11Hook] Failed to acquire ID3D11Device from game SwapChain.");
        return false;
    }

    m_activeSwapChain = swapChain;
    m_device->GetImmediateContext(&m_context);

    DXGI_SWAP_CHAIN_DESC desc = {};
    swapChain->GetDesc(&desc);
    m_hwnd = desc.OutputWindow;
    m_gpuInfo.backBufferWidth = desc.BufferDesc.Width;
    m_gpuInfo.backBufferHeight = desc.BufferDesc.Height;
    m_gpuInfo.backBufferFormat = desc.BufferDesc.Format;
    m_gpuInfo.windowed = (desc.Windowed != FALSE);
    const bool isFlipModel = (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                              desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
    m_gpuInfo.swapChainAllowsTearing = isFlipModel &&
                                       ((desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0) &&
                                       m_gpuInfo.windowed;

    QueryAdapterAndTearingInfo(swapChain);
    CreateRenderTarget(swapChain);

    if (m_hwnd && !m_origWndProc) {
        m_origWndProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(m_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&DetourWndProc))
        );
    }

    const auto dataDir = core::ConfigManager::GetDataDir();
    P5SDisplayFeatures::Get().UpdateDisplayDimensions(m_gpuInfo.backBufferWidth, m_gpuInfo.backBufferHeight);
    ui::Overlay::Get().Initialize(m_hwnd, m_device, m_context);
    FpsUnlocker::Get().Initialize();
    upscaler::P5SUpscalePipeline::Get().Initialize(m_device, m_context, dataDir);
    D3D11PipelineTracer::Get().Initialize(m_device, m_context, dataDir);

    core::LogInfo(
        "[D3D11Hook] Attached to game SwapChain @ 0x%p (%ux%u, fmt=%d, SwapEffect=%d, Buffers=%u, RTV=%s, HWND=0x%p, GPU=%s, Vendor=0x%04X, Tearing=%s)",
        swapChain,
        m_gpuInfo.backBufferWidth,
        m_gpuInfo.backBufferHeight,
        static_cast<int>(m_gpuInfo.backBufferFormat),
        static_cast<int>(desc.SwapEffect),
        desc.BufferCount,
        m_mainRtv ? "OK" : "NULL",
        m_hwnd,
        m_gpuInfo.adapterName.c_str(),
        m_gpuInfo.vendorId,
        m_gpuInfo.tearingSupported ? "Yes" : "No"
    );

    m_renderReady = true;
    return true;
}

void D3D11Hook::CreateRenderTarget(IDXGISwapChain* swapChain) {
    ReleaseRenderTarget();
    ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backBuffer.GetAddressOf()));
    if (FAILED(hr) || !backBuffer) {
        core::LogError("[D3D11Hook] SwapChain::GetBuffer(0) failed (hr=0x%08X)", static_cast<unsigned int>(hr));
        return;
    }

    hr = m_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &m_mainRtv);
    if (FAILED(hr) || !m_mainRtv) {
        D3D11_TEXTURE2D_DESC bbDesc = {};
        backBuffer->GetDesc(&bbDesc);
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rtvDesc.Format = (bbDesc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS)
                             ? DXGI_FORMAT_B8G8R8A8_UNORM
                             : DXGI_FORMAT_R8G8B8A8_UNORM;
        hr = m_device->CreateRenderTargetView(backBuffer.Get(), &rtvDesc, &m_mainRtv);
        if (FAILED(hr)) {
            core::LogError("[D3D11Hook] CreateRenderTargetView failed (hr=0x%08X, bbFmt=%d)",
                           static_cast<unsigned int>(hr), static_cast<int>(bbDesc.Format));
        }
    }
}

void D3D11Hook::ReleaseRenderTarget() {
    if (m_mainRtv) {
        m_mainRtv->Release();
        m_mainRtv = nullptr;
    }
}

void D3D11Hook::QueryAdapterAndTearingInfo(IDXGISwapChain* swapChain) {
    ComPtr<IDXGIDevice> dxgiDevice;
    if (SUCCEEDED(m_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.GetAddressOf())))) {
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf()))) {
            DXGI_ADAPTER_DESC desc = {};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                char utf8[256] = {};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr);
                m_gpuInfo.adapterName = utf8;
                m_gpuInfo.vendorId = desc.VendorId;
                m_gpuInfo.deviceId = desc.DeviceId;
                m_gpuInfo.dedicatedVideoMemoryMB = static_cast<uint64_t>(desc.DedicatedVideoMemory / (1024 * 1024));
            }
        }
    }

    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(swapChain->GetParent(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(factory5.GetAddressOf())))) {
        BOOL allowTearing = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
            m_gpuInfo.tearingSupported = (allowTearing == TRUE);
        }
    }
}

void D3D11Hook::HandleFrameStart(IDXGISwapChain* swapChain, const char* sourceName) {
    if (!m_renderReady || m_activeSwapChain != swapChain) {
        if (m_activeSwapChain != nullptr && m_activeSwapChain != swapChain) {
            core::LogInfo("[D3D11Hook] SwapChain changed in %s (0x%p -> 0x%p), re-attaching...",
                          sourceName, m_activeSwapChain, swapChain);
        }
        InitializeFromSwapChain(swapChain);
    }

    auto& cfg = core::ConfigManager::Get();
    // Throttle GetAsyncKeyState win32k syscalls to ~60Hz (16ms) to remove per-frame Render Thread jitter
    const uint64_t nowHotkeyMs = GetTickCount64();
    if (nowHotkeyMs - m_lastHotkeyPollMs >= 16ULL) {
        m_lastHotkeyPollMs = nowHotkeyMs;
        const bool insertDown = (GetAsyncKeyState(cfg.menuHotkey) & 0x8000) != 0;
        const bool homeDown   = (GetAsyncKeyState(cfg.toggleMiniHudHotkey) & 0x8000) != 0;
        const bool f8Down     = (GetAsyncKeyState(cfg.toggleFpsHotkey) & 0x8000) != 0;
        const bool f9Down     = (GetAsyncKeyState(cfg.cyclePresetHotkey) & 0x8000) != 0;
        const bool f10Down    = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
        const bool f11Down    = (GetAsyncKeyState(cfg.toggleBattleUiHotkey) & 0x8000) != 0;

        if (insertDown && !m_prevInsertDown) {
            ui::Overlay::Get().ToggleVisible();
        }
        if (homeDown && !m_prevHomeDown) {
            cfg.showMiniHud = !cfg.showMiniHud;
            core::LogInfo("[D3D11Hook] Mini HUD toggled via Home -> %s", cfg.showMiniHud ? "VISIBLE" : "HIDDEN");
        }
        if (f8Down && !m_prevF8Down) {
            FpsUnlocker::Get().ToggleHighFps();
        }
        if (f9Down && !m_prevF9Down) {
            FpsUnlocker::Get().CyclePreset();
        }
        if (f10Down && !m_prevF10Down) {
            D3D11PipelineTracer::Get().RequestCapture();
        }
        if (f11Down && !m_prevF11Down) {
            P5SDisplayFeatures::Get().ToggleHideBattleUi();
        }
        m_prevInsertDown = insertDown;
        m_prevHomeDown = homeDown;
        m_prevF8Down = f8Down;
        m_prevF9Down = f9Down;
        m_prevF10Down = f10Down;
        m_prevF11Down = f11Down;
    }

    m_presentFrames++;
    if (m_presentFrames == 1 || m_presentFrames == 2 || m_presentFrames == 60) {
        core::LogInfo("[D3D11Hook] %s frame #%llu (RTV=%s, OverlayVisible=%s)",
                      sourceName,
                      static_cast<unsigned long long>(m_presentFrames),
                      m_mainRtv ? "OK" : "NULL",
                      ui::Overlay::Get().IsVisible() ? "Yes" : "No");
    }

    // Arm Ultrawide FOV & Battle UI hooks early once rendering begins
    if (m_presentFrames == 15) {
        P5SDisplayFeatures::Get().EnsureRuntimeHooksReady();
    }

    // Arm the Steam v1.03 no-speedup high-FPS engine & Full-Res Menu 3D once rendering is stable (Denuvo fully unpacked)
    if (m_presentFrames == 90) {
        P5SDisplayFeatures::Get().EnsureRuntimeHooksReady();
        FpsUnlocker::Get().EnsureHighFpsEngineReady();
        P5SRenderScaleController::Get().SetFullResMenu3DEnabled(cfg.fullResMenu3D);
        P5SRenderScaleController::Get().SetForceDisableAaAndMotionBlur(cfg.forceDisableAaAndMotionBlur);
        m_startupScaleSyncStartMs = GetTickCount64();
        m_startupScaleSyncCount = 0;
    }

    // Startup auto-sync of saved QualityPreset -> P5S native RenderScale (+0x2276DB0 / g_RenderConfig):
    // Runs at frame 90 and re-checks briefly during the first 25s in case P5S reloads stale 0.7x from SYSTEM.BIN on title screen.
    if (cfg.autoSyncRenderScale && m_startupScaleSyncStartMs != 0 && m_startupScaleSyncCount < 4 &&
        (m_presentFrames == 90 || (m_presentFrames > 90 && (m_presentFrames % 30) == 0))) {
        const uint64_t elapsedMs = GetTickCount64() - m_startupScaleSyncStartMs;
        if (elapsedMs < 25000ULL) {
            auto& rsCtrl = P5SRenderScaleController::Get();
            const auto rsState = rsCtrl.ReadLiveState();
            if (rsState.supported) {
                const uint32_t desiredTenths = P5SRenderScaleController::TenthsForQualityPreset(
                    cfg.upscalerQuality, m_gpuInfo.backBufferWidth, m_gpuInfo.backBufferHeight);
                const float desiredFloat = static_cast<float>(desiredTenths) / 10.0f;
                const bool tenthsMismatch = (rsState.savedTenths != desiredTenths);
                const bool activeMismatch = (rsState.activeScaleX > 0.1f && std::fabs(rsState.activeScaleX - desiredFloat) > 0.02f);
                if (tenthsMismatch || activeMismatch) {
                    core::LogInfo(
                        "[RenderScale] Startup auto-sync applying saved preset %.1fx (game had saved=%u, activeX=%.2f).",
                        desiredFloat, rsState.savedTenths, rsState.activeScaleX);
                    if (rsCtrl.ApplyHotSwitch(desiredTenths, true)) {
                        m_startupScaleSyncCount++;
                    }
                }
            }
        } else {
            m_startupScaleSyncStartMs = 0;
        }
    }

    if (!m_autoDiagDone && m_presentFrames == 180) {
        m_autoDiagDone = true;
        core::LogInfo("[D3D11Hook] Running automatic one-time diagnostic scan at frame 180...");
        FpsUnlocker::Get().RunDiagnosticScan();
    }

    D3D11PipelineTracer::Get().OnBeforeOverlayRender();

    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    if (m_qpcFreq == 0) {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        m_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1;
    }
    float deltaSec = 1.0f / 60.0f;
    if (m_lastFrameQpc != 0 && nowQpc.QuadPart > m_lastFrameQpc) {
        const double dt = static_cast<double>(nowQpc.QuadPart - m_lastFrameQpc) / static_cast<double>(m_qpcFreq);
        deltaSec = static_cast<float>(std::clamp(dt, 0.0, 0.25));
    }
    m_lastFrameQpc = nowQpc.QuadPart;
    mods::PluginManager::Get().DispatchFrame(deltaSec);

    if (m_renderReady && m_mainRtv) {
        ui::Overlay::Get().Render(m_context, m_mainRtv);
    }
}

HRESULT WINAPI D3D11Hook::DetourPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags) {
    auto& self = D3D11Hook::Get();
    if (g_inPresentDetour) {
        return self.m_origPresent(swapChain, syncInterval, flags);
    }
    g_inPresentDetour = true;

    self.HandleFrameStart(swapChain, "Present");

    const bool canUseTearing = self.m_gpuInfo.tearingSupported && self.m_gpuInfo.swapChainAllowsTearing;
    FpsUnlocker::Get().OnBeforePresent(self.m_device, self.m_context, syncInterval, flags, canUseTearing);
    const HRESULT hr = self.m_origPresent(swapChain, syncInterval, flags);
    if (self.m_presentFrames <= 2) {
        core::LogInfo("[D3D11Hook] Present frame #%llu returned hr=0x%08X",
                      static_cast<unsigned long long>(self.m_presentFrames),
                      static_cast<unsigned int>(hr));
    }
    D3D11PipelineTracer::Get().OnAfterPresent(swapChain);
    FpsUnlocker::Get().OnAfterPresent();
    upscaler::P5SUpscalePipeline::Get().OnBeginFrame(swapChain, FpsUnlocker::Get().GetStats().currentFrameTimeMs);

    g_inPresentDetour = false;
    return hr;
}

HRESULT WINAPI D3D11Hook::DetourPresentAlt(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags) {
    auto& self = D3D11Hook::Get();
    if (g_inPresentDetour || !g_origPresentAlt) {
        return g_origPresentAlt ? g_origPresentAlt(swapChain, syncInterval, flags) : S_OK;
    }
    g_inPresentDetour = true;

    self.HandleFrameStart(swapChain, "Present(Alt)");

    const bool canUseTearing = self.m_gpuInfo.tearingSupported && self.m_gpuInfo.swapChainAllowsTearing;
    FpsUnlocker::Get().OnBeforePresent(self.m_device, self.m_context, syncInterval, flags, canUseTearing);
    const HRESULT hr = g_origPresentAlt(swapChain, syncInterval, flags);
    if (self.m_presentFrames <= 2) {
        core::LogInfo("[D3D11Hook] Present(Alt) frame #%llu returned hr=0x%08X",
                      static_cast<unsigned long long>(self.m_presentFrames),
                      static_cast<unsigned int>(hr));
    }
    FpsUnlocker::Get().OnAfterPresent();

    g_inPresentDetour = false;
    return hr;
}

HRESULT WINAPI D3D11Hook::DetourPresent1(
    IDXGISwapChain1* swapChain,
    UINT syncInterval,
    UINT presentFlags,
    const DXGI_PRESENT_PARAMETERS* presentParameters) {
    auto& self = D3D11Hook::Get();
    if (g_inPresentDetour) {
        return self.m_origPresent1(swapChain, syncInterval, presentFlags, presentParameters);
    }
    g_inPresentDetour = true;

    self.HandleFrameStart(swapChain, "Present1");

    const bool canUseTearing = self.m_gpuInfo.tearingSupported && self.m_gpuInfo.swapChainAllowsTearing;
    FpsUnlocker::Get().OnBeforePresent(self.m_device, self.m_context, syncInterval, presentFlags, canUseTearing);
    const HRESULT hr = self.m_origPresent1(swapChain, syncInterval, presentFlags, presentParameters);
    if (self.m_presentFrames <= 2) {
        core::LogInfo("[D3D11Hook] Present1 frame #%llu returned hr=0x%08X",
                      static_cast<unsigned long long>(self.m_presentFrames),
                      static_cast<unsigned int>(hr));
    }
    FpsUnlocker::Get().OnAfterPresent();

    g_inPresentDetour = false;
    return hr;
}

HRESULT WINAPI D3D11Hook::DetourResizeBuffers(
    IDXGISwapChain* swapChain,
    UINT bufferCount,
    UINT width,
    UINT height,
    DXGI_FORMAT newFormat,
    UINT swapChainFlags) {
    auto& self = D3D11Hook::Get();

    if (self.m_renderReady) {
        upscaler::P5SUpscalePipeline::Get().OnResizeBuffers();
        self.ReleaseRenderTarget();
    }

    const HRESULT hr = self.m_origResizeBuffers(swapChain, bufferCount, width, height, newFormat, swapChainFlags);

    if (SUCCEEDED(hr) && self.m_renderReady) {
        self.CreateRenderTarget(swapChain);
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (SUCCEEDED(swapChain->GetDesc(&desc))) {
            self.m_gpuInfo.backBufferWidth = desc.BufferDesc.Width;
            self.m_gpuInfo.backBufferHeight = desc.BufferDesc.Height;
            P5SDisplayFeatures::Get().UpdateDisplayDimensions(desc.BufferDesc.Width, desc.BufferDesc.Height);
            self.m_gpuInfo.backBufferFormat = desc.BufferDesc.Format;
            self.m_gpuInfo.windowed = (desc.Windowed != FALSE);
            const bool isFlipModel = (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                                      desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
            self.m_gpuInfo.swapChainAllowsTearing = isFlipModel &&
                                                    ((desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0) &&
                                                    self.m_gpuInfo.windowed;
        }
    }

    return hr;
}

LRESULT WINAPI D3D11Hook::DetourWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto& self = D3D11Hook::Get();

    if (ui::Overlay::Get().HandleWndProc(hwnd, msg, wParam, lParam)) {
        return 1;
    }

    return CallWindowProcW(self.m_origWndProc, hwnd, msg, wParam, lParam);
}

} // namespace p5s::hooks
