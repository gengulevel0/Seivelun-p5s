#pragma once

#include "core/config.hpp"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>

namespace p5s::ui {

class Overlay {
public:
    static Overlay& Get();

    bool Initialize(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context);
    void Shutdown();

    void Render(ID3D11DeviceContext* context, ID3D11RenderTargetView* rtv);
    bool HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void ToggleVisible();
    // True when main menu OR any native plugin interactive window is visible (locks game mouse/input)
    bool IsVisible() const;
    bool IsMainMenuVisible() const { return m_visible; }

    // Register extra UTF-8 text from native plugins so ImGui's shared font atlas includes all needed glyphs
    void AddExtraGlyphText(const char* utf8Text);

    // True while ImGui Win32/DX11 calls GetCursorPos/SetCursor internally so input-blocking hooks let ImGui through.
    static bool IsInsideImGuiCall();
    static bool WantsKeyboardCapture();

private:
    Overlay() = default;

    void ApplyTheme(core::UiTheme theme);
    void BuildFontAtlasLocked();
    void RebuildFontAtlasIfNeeded();
    void LoadAuthorAvatarTexture(ID3D11Device* device);
    void DrawMainWindow();
    void DrawTelemetryBanner();
    void DrawFpsBranch();
    void DrawUpscalerBranch();
    void DrawDisplayBranch();
    void DrawBattleUiBranch();
    void DrawModsBranch();
    void DrawSettingsBranch();
    void DrawHelpBranch();
    void DrawDiagnosticsSubSection();

    bool m_initialized = false;
    bool m_visible = false;
    int m_appliedTheme = -1;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_avatarSrv;
    double m_savedToastUntil = 0.0;
    double m_resetToastUntil = 0.0;
    double m_resAppliedToastUntil = 0.0;
    double m_emailCopiedToastUntil = 0.0;
    double m_modsRescannedToastUntil = 0.0;

    mutable std::mutex m_glyphMutex;
    std::string m_extraGlyphText;
    std::atomic<bool> m_fontAtlasDirty{false};
};

} // namespace p5s::ui
