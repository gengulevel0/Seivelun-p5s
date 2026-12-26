#pragma once

#include <d3d11.h>
#include <dxgi1_5.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>

namespace p5s::hooks {

struct GraphicsInfo {
    std::string adapterName;
    uint32_t vendorId = 0; // 0x10DE = NVIDIA, 0x1002 = AMD, 0x8086 = Intel
    uint32_t deviceId = 0;
    uint64_t dedicatedVideoMemoryMB = 0;
    uint32_t backBufferWidth = 0;
    uint32_t backBufferHeight = 0;
    DXGI_FORMAT backBufferFormat = DXGI_FORMAT_UNKNOWN;
    bool tearingSupported = false;
    bool swapChainAllowsTearing = false;
    bool windowed = true;
};

class D3D11Hook {
public:
    static D3D11Hook& Get();

    bool Initialize();
    void Shutdown();

    const GraphicsInfo& GetGraphicsInfo() const { return m_gpuInfo; }
    ID3D11Device* GetDevice() const { return m_device; }
    ID3D11DeviceContext* GetContext() const { return m_context; }
    ID3D11RenderTargetView* GetMainRTV() const { return m_mainRtv; }
    HWND GetGameWindow() const { return m_hwnd; }

    void LogWatchdogDiagnostics();
    void OnOverlayVisibilityChanged(bool visible);

private:
    D3D11Hook() = default;

    void HookSwapChainInstance(IDXGISwapChain* swapChain, const char* originTag);
    void InstallInputBlockHooks();
    void RemoveInputBlockHooks();

    static HRESULT WINAPI DetourCreateSwapChain(
        IDXGIFactory* factory,
        IUnknown* device,
        DXGI_SWAP_CHAIN_DESC* desc,
        IDXGISwapChain** swapChain
    );
    static HRESULT WINAPI DetourCreateSwapChainForHwnd(
        IDXGIFactory2* factory,
        IUnknown* device,
        HWND hwnd,
        const DXGI_SWAP_CHAIN_DESC1* desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
        IDXGIOutput* restrictToOutput,
        IDXGISwapChain1** swapChain
    );
    static HRESULT WINAPI DetourPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags);
    static HRESULT WINAPI DetourPresentAlt(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags);
    static HRESULT WINAPI DetourPresent1(
        IDXGISwapChain1* swapChain,
        UINT syncInterval,
        UINT presentFlags,
        const DXGI_PRESENT_PARAMETERS* presentParameters
    );
    static HRESULT WINAPI DetourResizeBuffers(
        IDXGISwapChain* swapChain,
        UINT bufferCount,
        UINT width,
        UINT height,
        DXGI_FORMAT newFormat,
        UINT swapChainFlags
    );
    static LRESULT WINAPI DetourWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void HandleFrameStart(IDXGISwapChain* swapChain, const char* sourceName);
    bool InitializeFromSwapChain(IDXGISwapChain* swapChain);
    void CreateRenderTarget(IDXGISwapChain* swapChain);
    void ReleaseRenderTarget();
    void QueryAdapterAndTearingInfo(IDXGISwapChain* swapChain);

    using FnCreateSwapChain = HRESULT(WINAPI*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
    using FnCreateSwapChainForHwnd = HRESULT(WINAPI*)(
        IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**
    );
    using FnPresent = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
    using FnPresent1 = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
    using FnResizeBuffers = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

    FnCreateSwapChain m_origCreateSwapChain = nullptr;
    FnCreateSwapChainForHwnd m_origCreateSwapChainForHwnd = nullptr;
    FnPresent m_origPresent = nullptr;
    FnPresent1 m_origPresent1 = nullptr;
    FnResizeBuffers m_origResizeBuffers = nullptr;
    WNDPROC m_origWndProc = nullptr;

    void* m_createSwapChainTarget = nullptr;
    void* m_createSwapChainForHwndTarget = nullptr;
    void* m_presentTarget = nullptr;
    void* m_present1Target = nullptr;
    void* m_resizeTarget = nullptr;

    std::mutex m_hookMutex;
    std::unordered_set<void*> m_hookedTargets;

    IDXGISwapChain* m_activeSwapChain = nullptr;
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11RenderTargetView* m_mainRtv = nullptr;
    HWND m_hwnd = nullptr;

    bool m_hooksInstalled = false;
    bool m_renderReady = false;
    bool m_autoDiagDone = false;
    uint64_t m_presentFrames = 0;
    uint64_t m_startupScaleSyncStartMs = 0;
    uint32_t m_startupScaleSyncCount = 0;
    uint64_t m_lastHotkeyPollMs = 0;
    int64_t m_lastFrameQpc = 0;
    int64_t m_qpcFreq = 0;
    GraphicsInfo m_gpuInfo{};

    bool m_prevInsertDown = false;
    bool m_prevHomeDown = false;
    bool m_prevF8Down = false;
    bool m_prevF9Down = false;
    bool m_prevF10Down = false;
    bool m_prevF11Down = false;
};

} // namespace p5s::hooks
