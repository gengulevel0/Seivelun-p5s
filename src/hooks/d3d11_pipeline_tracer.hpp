#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <cstdint>
#include <filesystem>
#include <string>

namespace p5s::hooks {

struct TracerStatus {
    bool hooksInstalled = false;
    bool deferredHooksInstalled = false;
    bool capturePending = false;
    bool capturing = false;
    uint32_t lastPassCount = 0;
    uint32_t lastDrawCalls = 0;
    std::string lastOutputPath;
    std::string summary = "Ready (Press F10 or click button in 3D gameplay)";
};

class D3D11PipelineTracer {
public:
    static D3D11PipelineTracer& Get();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& outputDir);
    void Shutdown();

    void RequestCapture();
    void OnBeforeOverlayRender();
    void OnAfterPresent(IDXGISwapChain* swapChain);

    const TracerStatus& GetStatus() const { return m_status; }

private:
    D3D11PipelineTracer() = default;

    // Immediate Context detours
    static void WINAPI DetourImmDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT startIndex, INT baseVertex);
    static void WINAPI DetourImmDraw(ID3D11DeviceContext* ctx, UINT vertexCount, UINT startVertex);
    static void WINAPI DetourImmDrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT indexCountPerInst, UINT instCount, UINT startIndex, INT baseVertex, UINT startInst);
    static void WINAPI DetourImmDrawInstanced(ID3D11DeviceContext* ctx, UINT vertexCountPerInst, UINT instCount, UINT startVertex, UINT startInst);
    static void WINAPI DetourImmOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
    static void WINAPI DetourImmDispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z);
    static void WINAPI DetourImmRSSetViewports(ID3D11DeviceContext* ctx, UINT numViewports, const D3D11_VIEWPORT* viewports);
    static void WINAPI DetourImmRSSetScissorRects(ID3D11DeviceContext* ctx, UINT numRects, const D3D11_RECT* rects);
    static void WINAPI DetourImmCopyResource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src);
    static void WINAPI DetourImmClearDSV(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth, UINT8 stencil);
    static void WINAPI DetourImmResolveSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT fmt);
    static void WINAPI DetourImmExecuteCommandList(ID3D11DeviceContext* ctx, ID3D11CommandList* cmdList, BOOL restoreState);
    static void WINAPI DetourImmClearState(ID3D11DeviceContext* ctx);

    // Deferred Context detours (P5S uses deferred command list recording)
    static void WINAPI DetourDefDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT startIndex, INT baseVertex);
    static void WINAPI DetourDefDraw(ID3D11DeviceContext* ctx, UINT vertexCount, UINT startVertex);
    static void WINAPI DetourDefDrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT indexCountPerInst, UINT instCount, UINT startIndex, INT baseVertex, UINT startInst);
    static void WINAPI DetourDefDrawInstanced(ID3D11DeviceContext* ctx, UINT vertexCountPerInst, UINT instCount, UINT startVertex, UINT startInst);
    static void WINAPI DetourDefOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
    static void WINAPI DetourDefDispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z);
    static void WINAPI DetourDefRSSetViewports(ID3D11DeviceContext* ctx, UINT numViewports, const D3D11_VIEWPORT* viewports);
    static void WINAPI DetourDefRSSetScissorRects(ID3D11DeviceContext* ctx, UINT numRects, const D3D11_RECT* rects);
    static void WINAPI DetourDefCopyResource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src);
    static void WINAPI DetourDefClearDSV(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth, UINT8 stencil);
    static void WINAPI DetourDefResolveSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT fmt);
    static void WINAPI DetourDefClearState(ID3D11DeviceContext* ctx);
    static HRESULT WINAPI DetourDefFinishCommandList(ID3D11DeviceContext* ctx, BOOL restoreDeferredState, ID3D11CommandList** ppCmdList);

    void RecordDrawEvent(ID3D11DeviceContext* ctx, bool isDeferred, const char* kind, UINT count);
    void RecordCopyOrResolve(bool isDeferred, const char* kind, ID3D11Resource* dst, ID3D11Resource* src);
    void RecordClearDSV(bool isDeferred, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth);
    void RecordDispatch(bool isDeferred, UINT x, UINT y, UINT z);
    void QueueConstantBuffersForReadback(ID3D11DeviceContext* ctx, uint32_t passIndex);
    void ReadbackQueuedConstantBuffers();
    void FlushReportToDisk();

    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_immediateCtx = nullptr;
    ID3D11Texture2D* m_backBufferPtr = nullptr;
    std::filesystem::path m_outputPath;
    TracerStatus m_status{};
};

} // namespace p5s::hooks
