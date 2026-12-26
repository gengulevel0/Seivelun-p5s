#include "ui/overlay.hpp"
#include "ui/author_avatar_data.hpp"
#include "ui/i18n.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"
#include "hooks/d3d11_hook.hpp"
#include "hooks/d3d11_pipeline_tracer.hpp"
#include "hooks/fps_unlocker.hpp"
#include "hooks/p5s_display_features.hpp"
#include "hooks/p5s_highfps_engine.hpp"
#include "hooks/p5s_highres_text.hpp"
#include "hooks/p5s_render_scale.hpp"
#include "mods/mod_manager.hpp"
#include "mods/plugin_manager.hpp"
#include "mods/rdb_loose_loader.hpp"
#include "mods/texture_override.hpp"
#include "upscaler/p5s_upscale_pipeline.hpp"

#include <objbase.h>
#include <shellapi.h>
#include <wincodec.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace p5s::ui {

namespace {

thread_local int g_inImGuiCallDepth = 0;
std::atomic<bool> g_wantsKeyboardCapture{false};

struct ScopedImGuiCall {
    ScopedImGuiCall()  { ++g_inImGuiCallDepth; }
    ~ScopedImGuiCall() { --g_inImGuiCallDepth; }
};

constexpr const char* kAuthorBilibiliUrl = "https://space.bilibili.com/409561082";
constexpr const char* kAuthorYouTubeUrl  = "https://www.youtube.com/@level0562";
constexpr const char* kAuthorEmail       = "satenruiko3100@gmail.com";

void OpenExternalUrl(const char* url) {
    ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
}

struct ThemeSemanticColors {
    ImVec4 ok;
    ImVec4 warn;
    ImVec4 err;
    ImVec4 activeBtn;
    ImVec4 activeBtnText;
    ImVec4 primaryBtn;
    ImVec4 primaryBtnText;
    ImVec4 expBtnActive;
    ImVec4 linkBtn;
};

ThemeSemanticColors GetSemanticColors(core::UiTheme theme) {
    switch (theme) {
        case core::UiTheme::Light:
            return {
                ImVec4(0.05f, 0.56f, 0.22f, 1.0f), // ok (deep emerald on white)
                ImVec4(0.76f, 0.38f, 0.00f, 1.0f), // warn (deep amber on white)
                ImVec4(0.78f, 0.10f, 0.14f, 1.0f), // err (crimson red on white)
                ImVec4(0.82f, 0.14f, 0.20f, 1.0f), // activeBtn
                ImVec4(1.00f, 1.00f, 1.00f, 1.0f), // activeBtnText
                ImVec4(0.78f, 0.13f, 0.19f, 1.0f), // primaryBtn
                ImVec4(1.00f, 1.00f, 1.00f, 1.0f), // primaryBtnText
                ImVec4(0.82f, 0.44f, 0.05f, 1.0f), // expBtnActive
                ImVec4(0.14f, 0.44f, 0.78f, 1.0f)  // linkBtn
            };
        case core::UiTheme::Dark:
            return {
                ImVec4(0.32f, 0.92f, 0.48f, 1.0f),
                ImVec4(0.95f, 0.76f, 0.26f, 1.0f),
                ImVec4(0.98f, 0.34f, 0.36f, 1.0f),
                ImVec4(0.34f, 0.36f, 0.42f, 1.0f),
                ImVec4(0.98f, 0.98f, 1.00f, 1.0f),
                ImVec4(0.28f, 0.30f, 0.36f, 1.0f),
                ImVec4(0.98f, 0.98f, 1.00f, 1.0f),
                ImVec4(0.68f, 0.46f, 0.14f, 1.0f),
                ImVec4(0.22f, 0.24f, 0.30f, 1.0f)
            };
        case core::UiTheme::Frenda:
            // Frenda Seivelun wallpaper palette: Cobalt Navy + Luminous Turquoise + Warm Amber-Gold Ribbon
            return {
                ImVec4(0.10f, 0.88f, 0.78f, 1.0f), // luminous turquoise ok
                ImVec4(0.98f, 0.74f, 0.24f, 1.0f), // warm golden-blonde / amber warn
                ImVec4(1.00f, 0.38f, 0.40f, 1.0f), // coral red err
                ImVec4(0.93f, 0.62f, 0.14f, 1.0f), // active warm amber-gold pill (distinct from teal hover!)
                ImVec4(0.04f, 0.08f, 0.14f, 1.0f), // crisp ink text on amber
                ImVec4(0.07f, 0.72f, 0.66f, 1.0f), // vibrant turquoise save button
                ImVec4(0.04f, 0.08f, 0.14f, 1.0f), // dark ink text on turquoise
                ImVec4(0.94f, 0.44f, 0.16f, 1.0f), // coral-amber for experimental FPS active
                ImVec4(0.12f, 0.34f, 0.66f, 1.0f)  // royal cape blue link button
            };
        case core::UiTheme::Default:
        default:
            return {
                ImVec4(0.30f, 0.95f, 0.45f, 1.0f),
                ImVec4(1.00f, 0.76f, 0.24f, 1.0f),
                ImVec4(1.00f, 0.36f, 0.38f, 1.0f),
                ImVec4(0.84f, 0.14f, 0.18f, 1.0f),
                ImVec4(0.98f, 0.98f, 0.99f, 1.0f),
                ImVec4(0.76f, 0.12f, 0.16f, 1.0f),
                ImVec4(0.98f, 0.98f, 0.99f, 1.0f),
                ImVec4(0.80f, 0.48f, 0.10f, 1.0f),
                ImVec4(0.24f, 0.26f, 0.33f, 1.0f)
            };
    }
}

std::string FormatLocalizedQualityPreset(
    core::UpscalerQuality q,
    uint32_t displayW,
    uint32_t displayH,
    core::UpscalerBackend backend) {
    const uint32_t tenths = hooks::P5SRenderScaleController::TenthsForQualityPreset(q, displayW, displayH);
    uint32_t rw = 0, rh = 0;
    hooks::P5SRenderScaleController::ComputeRenderDims(displayW, displayH, tenths, rw, rh);

    const bool isDlaa = (backend == core::UpscalerBackend::DLSS);
    const char* name = "";
    switch (q) {
        case core::UpscalerQuality::SuperSample20: name = Tr(isDlaa ? StrId::PresetSsaa20Dlaa : StrId::PresetSsaa20Native); break;
        case core::UpscalerQuality::SuperSample15: name = Tr(isDlaa ? StrId::PresetSsaa15Dlaa : StrId::PresetSsaa15Native); break;
        case core::UpscalerQuality::NativeAA:      name = Tr(isDlaa ? StrId::PresetNativeDlaa : StrId::PresetNativeAa);     break;
        case core::UpscalerQuality::UltraQuality:  name = Tr(StrId::PresetUltraQuality); break;
        case core::UpscalerQuality::Quality:       name = Tr(StrId::PresetQuality);      break;
        case core::UpscalerQuality::Balanced:      name = Tr(StrId::PresetBalanced);     break;
        case core::UpscalerQuality::Performance:   name = Tr(StrId::PresetPerformance);  break;
    }

    char buf[160];
    if (displayW > 0 && displayH > 0) {
        std::snprintf(buf, sizeof(buf), "%s (%ux%u)", name, rw, rh);
    } else {
        std::snprintf(buf, sizeof(buf), "%s", name);
    }
    return buf;
}

std::string FormatCompactUpscalerTag(const core::Config& cfg) {
    const char* bk = nullptr;
    switch (cfg.upscalerBackend) {
        case core::UpscalerBackend::DLSS: bk = "DLSS"; break;
        case core::UpscalerBackend::FSR4: bk = "FSR4"; break;
        case core::UpscalerBackend::XeSS: bk = "XeSS"; break;
        case core::UpscalerBackend::None:
        default:
            return std::string("SR:") + Tr(StrId::MiniHudOff);
    }
    const char* qTag = "0.7x";
    switch (cfg.upscalerQuality) {
        case core::UpscalerQuality::SuperSample20: qTag = "2.0x"; break;
        case core::UpscalerQuality::SuperSample15: qTag = "1.5x"; break;
        case core::UpscalerQuality::NativeAA:      qTag = (cfg.upscalerBackend == core::UpscalerBackend::DLSS) ? "DLAA" : "NativeAA"; break;
        case core::UpscalerQuality::UltraQuality:  qTag = "0.8x"; break;
        case core::UpscalerQuality::Quality:       qTag = "0.7x"; break;
        case core::UpscalerQuality::Balanced:      qTag = "0.6x"; break;
        case core::UpscalerQuality::Performance:   qTag = "0.5x"; break;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %s", bk, qTag);
    return buf;
}

// Reusable numeric float slider with [-], [+], and one-click Reset to default value
bool SliderFloatWithControls(
    const char* idTag,
    const char* label,
    float* value,
    float minVal,
    float maxVal,
    float step,
    float defaultVal,
    const char* fmt,
    float uiScale) {
    bool changed = false;
    ImGui::PushID(idTag);

    const float btnW = 24.0f * uiScale;
    const float resetW = 46.0f * uiScale;
    const float sliderW = std::max(110.0f * uiScale, ImGui::CalcItemWidth() - (btnW * 2.0f + resetW + 20.0f * uiScale));

    if (ImGui::Button("-", ImVec2(btnW, 0.0f))) {
        *value = std::clamp(*value - step, minVal, maxVal);
        changed = true;
    }
    ImGui::SameLine(0.0f, 3.0f * uiScale);

    ImGui::SetNextItemWidth(sliderW);
    if (ImGui::SliderFloat("##v", value, minVal, maxVal, fmt)) {
        changed = true;
    }
    ImGui::SameLine(0.0f, 3.0f * uiScale);

    if (ImGui::Button("+", ImVec2(btnW, 0.0f))) {
        *value = std::clamp(*value + step, minVal, maxVal);
        changed = true;
    }
    ImGui::SameLine(0.0f, 4.0f * uiScale);

    if (ImGui::Button(Tr(StrId::BtnReset), ImVec2(resetW, 0.0f))) {
        if (std::fabs(*value - defaultVal) > 1e-4f) {
            *value = defaultVal;
            changed = true;
        }
    }
    if (label && label[0] != '\0') {
        // Strip ###ID suffix from display label if present
        std::string disp(label);
        const size_t hashPos = disp.find("##");
        if (hashPos != std::string::npos) disp.resize(hashPos);
        if (!disp.empty()) {
            ImGui::SameLine(0.0f, 6.0f * uiScale);
            ImGui::TextUnformatted(disp.c_str());
        }
    }

    ImGui::PopID();
    return changed;
}

bool SliderIntWithControls(
    const char* idTag,
    int* value,
    int minVal,
    int maxVal,
    int step,
    int defaultVal,
    const char* fmt,
    float sliderWidth,
    float uiScale) {
    bool changed = false;
    ImGui::PushID(idTag);

    const float btnW = 24.0f * uiScale;
    const float resetW = 46.0f * uiScale;

    if (ImGui::Button("-", ImVec2(btnW, 0.0f))) {
        *value = std::clamp(*value - step, minVal, maxVal);
        changed = true;
    }
    ImGui::SameLine(0.0f, 3.0f * uiScale);

    ImGui::SetNextItemWidth(sliderWidth);
    if (ImGui::SliderInt("##vi", value, minVal, maxVal, fmt)) {
        changed = true;
    }
    ImGui::SameLine(0.0f, 3.0f * uiScale);

    if (ImGui::Button("+", ImVec2(btnW, 0.0f))) {
        *value = std::clamp(*value + step, minVal, maxVal);
        changed = true;
    }
    ImGui::SameLine(0.0f, 4.0f * uiScale);

    if (ImGui::Button(Tr(StrId::BtnReset), ImVec2(resetW, 0.0f))) {
        if (*value != defaultVal) {
            *value = defaultVal;
            changed = true;
        }
    }

    ImGui::PopID();
    return changed;
}

} // namespace

bool Overlay::IsInsideImGuiCall() {
    return g_inImGuiCallDepth > 0;
}

bool Overlay::WantsKeyboardCapture() {
    return g_wantsKeyboardCapture.load(std::memory_order_relaxed);
}

Overlay& Overlay::Get() {
    static Overlay instance;
    return instance;
}

bool Overlay::IsVisible() const {
    return m_visible || mods::PluginManager::Get().AnyPluginWantsInput();
}

void Overlay::AddExtraGlyphText(const char* utf8Text) {
    if (!utf8Text || !*utf8Text) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_glyphMutex);
    if (m_extraGlyphText.find(utf8Text) != std::string::npos) {
        return;
    }
    if (m_extraGlyphText.size() < 512 * 1024) {
        m_extraGlyphText.append(utf8Text);
        m_extraGlyphText.push_back('\n');
        m_fontAtlasDirty.store(true, std::memory_order_release);
    }
}

void Overlay::BuildFontAtlasLocked() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    static ImVector<ImWchar> s_glyphRanges;
    s_glyphRanges.clear();
    {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
        builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        std::string allUiText;
        CollectAllGlyphText(allUiText);
        builder.AddText(allUiText.c_str());
        if (!m_extraGlyphText.empty()) {
            builder.AddText(m_extraGlyphText.c_str());
        }
        builder.BuildRanges(&s_glyphRanges);
    }

    const char* kYaheiPath  = "C:\\Windows\\Fonts\\msyh.ttc";
    const char* kYuGothPath = "C:\\Windows\\Fonts\\YuGothM.ttc";
    const char* kMeiryoPath = "C:\\Windows\\Fonts\\meiryo.ttc";
    const char* kMalgunPath = "C:\\Windows\\Fonts\\malgun.ttf";
    const char* kSegoePath  = "C:\\Windows\\Fonts\\segoeui.ttf";

    const bool hasYahei  = (GetFileAttributesA(kYaheiPath) != INVALID_FILE_ATTRIBUTES);
    const bool hasYuGoth = (GetFileAttributesA(kYuGothPath) != INVALID_FILE_ATTRIBUTES);
    const bool hasMeiryo = (GetFileAttributesA(kMeiryoPath) != INVALID_FILE_ATTRIBUTES);
    const bool hasMalgun = (GetFileAttributesA(kMalgunPath) != INVALID_FILE_ATTRIBUTES);
    const bool hasSegoe  = (GetFileAttributesA(kSegoePath) != INVALID_FILE_ATTRIBUTES);

    // Bake font at 26px with clean 1x oversampling + FontGlobalScale = 18/26 so full CJK + plugin glyphs fit in a fast 2048x2048 atlas and stay sharp up to 1.8x scale
    ImFontConfig fontCfg;
    fontCfg.OversampleH = 1;
    fontCfg.OversampleV = 1;
    fontCfg.PixelSnapH = false;

    constexpr float kBakedFontPx = 26.0f;
    constexpr float kBaseLogicalPx = 18.0f;

    const char* primaryFont = nullptr;
    if (hasYahei) {
        primaryFont = kYaheiPath;
    } else if (hasYuGoth) {
        primaryFont = kYuGothPath;
    } else if (hasMeiryo) {
        primaryFont = kMeiryoPath;
    } else if (hasMalgun) {
        primaryFont = kMalgunPath;
    } else if (hasSegoe) {
        primaryFont = kSegoePath;
    }

    if (primaryFont) {
        io.Fonts->AddFontFromFileTTF(primaryFont, kBakedFontPx, &fontCfg, s_glyphRanges.Data);

        ImFontConfig mergeCfg = fontCfg;
        mergeCfg.MergeMode = true;

        // Merge Japanese fallback font (Kana/Kanji) if not already primary
        const char* jpFallback = hasYuGoth ? kYuGothPath : (hasMeiryo ? kMeiryoPath : nullptr);
        if (jpFallback && jpFallback != primaryFont) {
            io.Fonts->AddFontFromFileTTF(jpFallback, kBakedFontPx, &mergeCfg, s_glyphRanges.Data);
        }
        // Merge Korean fallback font (Malgun Gothic Hangul) if not already primary
        if (hasMalgun && kMalgunPath != primaryFont) {
            io.Fonts->AddFontFromFileTTF(kMalgunPath, kBakedFontPx, &mergeCfg, s_glyphRanges.Data);
        }
        io.FontGlobalScale = kBaseLogicalPx / kBakedFontPx;
    } else {
        io.Fonts->AddFontDefault();
    }
    m_fontAtlasDirty.store(false, std::memory_order_release);
}

void Overlay::RebuildFontAtlasIfNeeded() {
    if (!m_fontAtlasDirty.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_glyphMutex);
    if (!m_fontAtlasDirty.load(std::memory_order_acquire)) {
        return;
    }
    BuildFontAtlasLocked();
    ImGui_ImplDX11_InvalidateDeviceObjects();
    const bool ok = ImGui_ImplDX11_CreateDeviceObjects();
    unsigned char* pixels = nullptr;
    int atlasW = 0, atlasH = 0;
    ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&pixels, &atlasW, &atlasH);
    core::LogInfo("[Overlay] Rebuilt shared ImGui font atlas with plugin glyphs (%dx%d, DeviceObjects=%s).",
                  atlasW, atlasH, ok ? "OK" : "FAILED");
}

bool Overlay::Initialize(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context) {
    if (m_initialized) {
        return true;
    }

    ScopedImGuiCall guard;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    {
        std::lock_guard<std::mutex> lock(m_glyphMutex);
        BuildFontAtlasLocked();
    }

    ApplyTheme(core::ConfigManager::Get().theme);

    if (!ImGui_ImplWin32_Init(hwnd)) {
        core::LogError("[Overlay] ImGui_ImplWin32_Init failed.");
        return false;
    }
    if (!ImGui_ImplDX11_Init(device, context)) {
        core::LogError("[Overlay] ImGui_ImplDX11_Init failed.");
        ImGui_ImplWin32_Shutdown();
        return false;
    }

    const bool devObjOk = ImGui_ImplDX11_CreateDeviceObjects();
    LoadAuthorAvatarTexture(device);
    unsigned char* pixels = nullptr;
    int atlasW = 0, atlasH = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &atlasW, &atlasH);

    m_visible = core::ConfigManager::Get().showOverlayOnStartup;
    m_initialized = true;
    if (m_visible) {
        hooks::D3D11Hook::Get().OnOverlayVisibilityChanged(true);
    }
    core::LogInfo("[Overlay] Seivelun Framework UI initialized (Lang=%s, Theme=%s, Atlas=%dx%d, DeviceObjects=%s).",
                  GetLanguageNativeName(GetActiveLanguage()),
                  core::ConfigManager::ThemeToString(core::ConfigManager::Get().theme),
                  atlasW, atlasH,
                  devObjOk ? "OK" : "FAILED");
    return true;
}

void Overlay::LoadAuthorAvatarTexture(ID3D11Device* device) {
    m_avatarSrv.Reset();
    if (!device) {
        return;
    }

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needCoUninit = SUCCEEDED(hrCo);

    UINT width = 0;
    UINT height = 0;
    std::vector<uint8_t> rgba;
    bool decoded = false;

    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        Microsoft::WRL::ComPtr<IWICStream> stream;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;

        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(kAuthorAvatarJpeg), static_cast<DWORD>(sizeof(kAuthorAvatarJpeg)))) &&
            SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) &&
            SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
            SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(converter->GetSize(&width, &height)) &&
            width > 0 && height > 0) {
            rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
            if (SUCCEEDED(converter->CopyPixels(nullptr, width * 4u, static_cast<UINT>(rgba.size()), rgba.data()))) {
                decoded = true;
            }
        }
    }

    if (needCoUninit) {
        CoUninitialize();
    }

    if (!decoded) {
        core::LogWarn("[Overlay] WIC failed to decode embedded author avatar JPEG.");
        return;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = rgba.data();
    initData.SysMemPitch = width * 4u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &initData, &tex))) {
        core::LogWarn("[Overlay] CreateTexture2D failed for author avatar.");
        return;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;

    if (FAILED(device->CreateShaderResourceView(tex.Get(), &srvDesc, &m_avatarSrv))) {
        core::LogWarn("[Overlay] CreateShaderResourceView failed for author avatar.");
        m_avatarSrv.Reset();
        return;
    }

    core::LogInfo("[Overlay] Embedded author avatar texture created (%ux%u).", width, height);
}

void Overlay::Shutdown() {
    if (!m_initialized) {
        return;
    }
    ScopedImGuiCall guard;
    g_wantsKeyboardCapture.store(false, std::memory_order_relaxed);
    m_avatarSrv.Reset();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    m_initialized = false;
}

void Overlay::ToggleVisible() {
    m_visible = !m_visible;
    const bool effectiveVisible = IsVisible();
    hooks::D3D11Hook::Get().OnOverlayVisibilityChanged(effectiveVisible);
    if (!effectiveVisible) {
        g_wantsKeyboardCapture.store(false, std::memory_order_relaxed);
    }
    core::LogInfo("[Overlay] Menu visibility toggled -> %s", m_visible ? "VISIBLE" : "HIDDEN");
}

bool Overlay::HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!m_initialized) {
        return false;
    }

    // Allow native plugins to observe hotkeys even when the overlay is hidden
    if (mods::PluginManager::Get().DispatchWndProc(hwnd, msg, wParam, lParam)) {
        return true;
    }

    if (!IsVisible()) {
        return false;
    }

    ScopedImGuiCall guard;
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);

    // Keep standard arrow cursor visible and block game from hiding/overriding cursor while menu is open
    if (msg == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return true;
    }

    // Unconditionally swallow ALL mouse & raw-input events while menu is open so moving/clicking anywhere never rotates camera or triggers game UI!
    if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
        msg == WM_INPUT ||
        msg == WM_MOUSEACTIVATE ||
        msg == WM_NCMOUSEMOVE ||
        (msg >= WM_NCLBUTTONDOWN && msg <= WM_NCMBUTTONDBLCLK)) {
        return true;
    }

    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantCaptureKeyboard && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP || msg == WM_CHAR)) {
        return true;
    }
    return false;
}

void Overlay::ApplyTheme(core::UiTheme theme) {
    m_appliedTheme = static_cast<int>(theme);

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding    = 4.0f;
    style.ChildRounding     = 3.0f;
    style.FrameRounding     = 3.0f;
    style.PopupRounding     = 3.0f;
    style.GrabRounding      = 3.0f;
    style.ScrollbarRounding = 3.0f;
    style.WindowBorderSize  = 1.0f;
    style.FrameBorderSize   = (theme == core::UiTheme::Light || theme == core::UiTheme::Frenda) ? 1.0f : 0.0f;
    style.WindowPadding     = ImVec2(12.0f, 10.0f);
    style.ItemSpacing       = ImVec2(8.0f, 6.0f);
    style.FramePadding      = ImVec2(8.0f, 4.5f);
    style.IndentSpacing     = 14.0f;

    ImVec4* c = style.Colors;

    if (theme == core::UiTheme::Light) {
        // Clean Crisp White / Light Paper Theme
        c[ImGuiCol_Text]                 = ImVec4(0.10f, 0.11f, 0.14f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.42f, 0.45f, 0.50f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.96f, 0.965f, 0.975f, 0.96f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.92f, 0.93f, 0.95f, 0.92f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.98f, 0.985f, 0.99f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.72f, 0.75f, 0.80f, 0.85f);
        c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.87f, 0.89f, 0.92f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.81f, 0.84f, 0.89f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.74f, 0.78f, 0.85f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.86f, 0.88f, 0.91f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.82f, 0.14f, 0.20f, 1.00f);
        c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.90f, 0.91f, 0.94f, 0.92f);
        c[ImGuiCol_MenuBarBg]            = ImVec4(0.91f, 0.92f, 0.94f, 1.00f);
        c[ImGuiCol_ScrollbarBg]          = ImVec4(0.90f, 0.91f, 0.93f, 0.80f);
        c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.68f, 0.71f, 0.76f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.56f, 0.60f, 0.66f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.82f, 0.14f, 0.20f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.82f, 0.14f, 0.20f, 1.00f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.82f, 0.14f, 0.20f, 1.00f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.92f, 0.20f, 0.26f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.85f, 0.87f, 0.91f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.77f, 0.81f, 0.87f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.70f, 0.74f, 0.82f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.86f, 0.88f, 0.92f, 1.00f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.92f, 0.82f, 0.83f, 1.00f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.88f, 0.72f, 0.74f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.76f, 0.79f, 0.84f, 0.90f);
        c[ImGuiCol_ResizeGrip]           = ImVec4(0.82f, 0.14f, 0.20f, 0.40f);
        c[ImGuiCol_ResizeGripHovered]    = ImVec4(0.82f, 0.14f, 0.20f, 0.75f);
        c[ImGuiCol_ResizeGripActive]     = ImVec4(0.82f, 0.14f, 0.20f, 1.00f);
        c[ImGuiCol_PlotLines]            = ImVec4(0.80f, 0.14f, 0.20f, 1.00f);
        c[ImGuiCol_PlotLinesHovered]     = ImVec4(0.95f, 0.28f, 0.34f, 1.00f);
    } else if (theme == core::UiTheme::Dark) {
        // Pure Matte Black / Monochrome Dark Theme
        c[ImGuiCol_Text]                 = ImVec4(0.93f, 0.94f, 0.95f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.52f, 0.54f, 0.58f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.03f, 0.03f, 0.035f, 0.96f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.055f, 0.055f, 0.06f, 0.94f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.045f, 0.045f, 0.055f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.22f, 0.23f, 0.26f, 0.80f);
        c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.11f, 0.115f, 0.13f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.17f, 0.18f, 0.20f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.24f, 0.25f, 0.29f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.04f, 0.04f, 0.045f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.11f, 0.115f, 0.13f, 1.00f);
        c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.04f, 0.04f, 0.045f, 0.90f);
        c[ImGuiCol_MenuBarBg]            = ImVec4(0.06f, 0.06f, 0.07f, 1.00f);
        c[ImGuiCol_ScrollbarBg]          = ImVec4(0.04f, 0.04f, 0.045f, 0.85f);
        c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.24f, 0.25f, 0.28f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.36f, 0.38f, 0.42f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.55f, 0.58f, 0.64f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.92f, 0.94f, 0.98f, 1.00f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.70f, 0.73f, 0.78f, 1.00f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.14f, 0.145f, 0.165f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.22f, 0.23f, 0.26f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.30f, 0.32f, 0.36f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.12f, 0.125f, 0.145f, 1.00f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.19f, 0.20f, 0.23f, 1.00f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.26f, 0.28f, 0.32f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.20f, 0.21f, 0.24f, 0.90f);
        c[ImGuiCol_ResizeGrip]           = ImVec4(0.45f, 0.47f, 0.52f, 0.35f);
        c[ImGuiCol_ResizeGripHovered]    = ImVec4(0.75f, 0.78f, 0.84f, 0.75f);
        c[ImGuiCol_ResizeGripActive]     = ImVec4(0.95f, 0.96f, 1.00f, 1.00f);
        c[ImGuiCol_PlotLines]            = ImVec4(0.84f, 0.87f, 0.92f, 1.00f);
        c[ImGuiCol_PlotLinesHovered]     = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
    } else if (theme == core::UiTheme::Frenda) {
        // Frenda Seivelun Custom Palette (inspired by the Persona-style Frenda AOA wallpaper):
        // Deep Cobalt-Navy base + Luminous Turquoise halftone accents + Royal Cape Blue + Amber-Gold ribbon
        c[ImGuiCol_Text]                 = ImVec4(0.95f, 0.98f, 1.00f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.62f, 0.78f, 0.84f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.045f, 0.110f, 0.205f, 0.95f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.060f, 0.145f, 0.250f, 0.90f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.050f, 0.125f, 0.225f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.07f, 0.76f, 0.70f, 0.78f);
        c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.095f, 0.215f, 0.365f, 0.95f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.130f, 0.305f, 0.490f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.080f, 0.560f, 0.540f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.055f, 0.160f, 0.310f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.065f, 0.550f, 0.530f, 1.00f);
        c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.055f, 0.160f, 0.310f, 0.90f);
        c[ImGuiCol_MenuBarBg]            = ImVec4(0.060f, 0.165f, 0.295f, 1.00f);
        c[ImGuiCol_ScrollbarBg]          = ImVec4(0.040f, 0.100f, 0.180f, 0.85f);
        c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.110f, 0.440f, 0.560f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.080f, 0.740f, 0.680f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.95f, 0.67f, 0.18f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.96f, 0.72f, 0.22f, 1.00f); // Golden-blonde / amber check
        c[ImGuiCol_SliderGrab]           = ImVec4(0.08f, 0.82f, 0.74f, 1.00f); // Bright turquoise slider
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.96f, 0.68f, 0.20f, 1.00f); // Amber ribbon active
        c[ImGuiCol_Button]               = ImVec4(0.115f, 0.310f, 0.595f, 0.95f); // Royal cape blue
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.080f, 0.630f, 0.600f, 1.00f); // Vibrant teal hover
        c[ImGuiCol_ButtonActive]         = ImVec4(0.90f, 0.58f, 0.14f, 1.00f);    // Warm ribbon amber press
        c[ImGuiCol_Header]               = ImVec4(0.095f, 0.265f, 0.475f, 0.95f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.080f, 0.560f, 0.545f, 0.96f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.070f, 0.680f, 0.640f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.08f, 0.72f, 0.68f, 0.55f);
        c[ImGuiCol_ResizeGrip]           = ImVec4(0.95f, 0.68f, 0.20f, 0.45f);
        c[ImGuiCol_ResizeGripHovered]    = ImVec4(0.96f, 0.72f, 0.24f, 0.85f);
        c[ImGuiCol_ResizeGripActive]     = ImVec4(0.08f, 0.85f, 0.78f, 1.00f);
        c[ImGuiCol_PlotLines]            = ImVec4(0.96f, 0.73f, 0.24f, 1.00f);
        c[ImGuiCol_PlotLinesHovered]     = ImVec4(0.10f, 0.92f, 0.84f, 1.00f);
    } else {
        // Default: Persona 5 Crimson Red + Dark Charcoal (Original)
        c[ImGuiCol_Text]                 = ImVec4(0.94f, 0.94f, 0.96f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.58f, 0.60f, 0.65f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.08f, 0.085f, 0.10f, 0.94f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.10f, 0.105f, 0.125f, 0.90f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.10f, 0.105f, 0.13f, 0.96f);
        c[ImGuiCol_Border]               = ImVec4(0.28f, 0.30f, 0.36f, 0.65f);
        c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.16f, 0.17f, 0.20f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.23f, 0.24f, 0.29f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.30f, 0.32f, 0.38f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.11f, 0.115f, 0.14f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.76f, 0.12f, 0.16f, 1.00f);
        c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.11f, 0.115f, 0.14f, 0.85f);
        c[ImGuiCol_MenuBarBg]            = ImVec4(0.12f, 0.125f, 0.15f, 1.00f);
        c[ImGuiCol_ScrollbarBg]          = ImVec4(0.09f, 0.095f, 0.11f, 0.75f);
        c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.28f, 0.30f, 0.36f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.40f, 0.42f, 0.49f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.82f, 0.14f, 0.18f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.95f, 0.22f, 0.26f, 1.00f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.84f, 0.16f, 0.20f, 1.00f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.96f, 0.24f, 0.28f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.20f, 0.21f, 0.26f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.30f, 0.31f, 0.38f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.82f, 0.14f, 0.18f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.15f, 0.16f, 0.20f, 1.00f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.68f, 0.12f, 0.16f, 0.90f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.84f, 0.15f, 0.20f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.28f, 0.30f, 0.36f, 0.70f);
        c[ImGuiCol_ResizeGrip]           = ImVec4(0.84f, 0.16f, 0.20f, 0.35f);
        c[ImGuiCol_ResizeGripHovered]    = ImVec4(0.90f, 0.20f, 0.24f, 0.75f);
        c[ImGuiCol_ResizeGripActive]     = ImVec4(0.98f, 0.24f, 0.28f, 1.00f);
        c[ImGuiCol_PlotLines]            = ImVec4(0.96f, 0.28f, 0.32f, 1.00f);
        c[ImGuiCol_PlotLinesHovered]     = ImVec4(1.00f, 0.45f, 0.48f, 1.00f);
    }
}

void Overlay::Render(ID3D11DeviceContext* context, ID3D11RenderTargetView* rtv) {
    if (!m_initialized || !context || !rtv) {
        return;
    }

    auto& cfg = core::ConfigManager::Get();
    auto& pluginMgr = mods::PluginManager::Get();
    const bool anyVisible = IsVisible();
    if (!anyVisible && !cfg.showMiniHud && !pluginMgr.HasOverlayWindows()) {
        return;
    }

    ScopedImGuiCall guard;
    RebuildFontAtlasIfNeeded();
    if (m_appliedTheme != static_cast<int>(cfg.theme)) {
        ApplyTheme(cfg.theme);
    }

    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* prevDsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::GetIO().MouseDrawCursor = anyVisible;
    g_wantsKeyboardCapture.store(anyVisible && ImGui::GetIO().WantCaptureKeyboard, std::memory_order_relaxed);

    if (cfg.showMiniHud) {
        DrawTelemetryBanner();
    }

    if (m_visible) {
        DrawMainWindow();
    }

    pluginMgr.DrawOverlayWindows();

    ImGui::Render();

    context->OMSetRenderTargets(1, &rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
    for (auto* r : prevRtvs) {
        if (r) r->Release();
    }
    if (prevDsv) {
        prevDsv->Release();
    }
}

void Overlay::DrawTelemetryBanner() {
    const auto& cfg = core::ConfigManager::Get();
    const auto& stats = hooks::FpsUnlocker::Get().GetStats();
    const auto& gpu = hooks::D3D11Hook::Get().GetGraphicsInfo();
    uint32_t uRenW = 0, uRenH = 0, uDispW = 0, uDispH = 0;
    upscaler::P5SUpscalePipeline::Get().GetFastHudMetrics(uRenW, uRenH, uDispW, uDispH);
    const float hScale = std::clamp(cfg.hudScale, 0.75f, 1.80f);

    // Zero-allocation fixed stack buffer (eliminates per-frame heap allocs & mutex locks on Render Thread!)
    struct FastHudSegment {
        char text[96];
        char widthRef[96];
    };
    FastHudSegment segs[7]{};
    int segCount = 0;

    auto pushSeg = [&](const char* txt, const char* ref) {
        if (segCount >= 7) return;
        std::snprintf(segs[segCount].text, sizeof(segs[segCount].text), "%s", txt);
        std::snprintf(segs[segCount].widthRef, sizeof(segs[segCount].widthRef), "%s", ref);
        segCount++;
    };

    char part[96];
    if (cfg.hudShowBrand) {
        static constexpr const char* kBrand = "Seivelun v" SEIVELUN_VERSION;
        pushSeg(kBrand, kBrand);
    }
    if (cfg.hudShowFps) {
        std::snprintf(part, sizeof(part), "%5.1f FPS", stats.avgFps);
        pushSeg(part, "999.9 FPS");
    }
    if (cfg.hudShowLow) {
        std::snprintf(part, sizeof(part), "1%%Low %5.1f", stats.onePercentLowFps);
        pushSeg(part, "1%Low 999.9");
    }
    if (cfg.hudShowFrametime) {
        std::snprintf(part, sizeof(part), "%5.2f ms", stats.currentFrameTimeMs);
        pushSeg(part, "99.99 ms");
    }
    if (cfg.hudShowUpscaler) {
        const char* bk = nullptr;
        switch (cfg.upscalerBackend) {
            case core::UpscalerBackend::DLSS: bk = "DLSS"; break;
            case core::UpscalerBackend::FSR4: bk = "FSR4"; break;
            case core::UpscalerBackend::XeSS: bk = "XeSS"; break;
            case core::UpscalerBackend::None:
            default: break;
        }
        if (!bk) {
            std::snprintf(part, sizeof(part), "SR:%s", Tr(StrId::MiniHudOff));
        } else {
            const char* qTag = "0.7x";
            switch (cfg.upscalerQuality) {
                case core::UpscalerQuality::SuperSample20: qTag = "2.0x"; break;
                case core::UpscalerQuality::SuperSample15: qTag = "1.5x"; break;
                case core::UpscalerQuality::NativeAA:      qTag = (cfg.upscalerBackend == core::UpscalerBackend::DLSS) ? "DLAA" : "NativeAA"; break;
                case core::UpscalerQuality::UltraQuality:  qTag = "0.8x"; break;
                case core::UpscalerQuality::Quality:       qTag = "0.7x"; break;
                case core::UpscalerQuality::Balanced:      qTag = "0.6x"; break;
                case core::UpscalerQuality::Performance:   qTag = "0.5x"; break;
            }
            std::snprintf(part, sizeof(part), "%s %s", bk, qTag);
        }
        pushSeg(part, part);
    }
    if (cfg.hudShowResolution) {
        const uint32_t dispW = gpu.backBufferWidth > 0 ? gpu.backBufferWidth : uDispW;
        const uint32_t dispH = gpu.backBufferHeight > 0 ? gpu.backBufferHeight : uDispH;
        const uint32_t renW  = uRenW > 0 ? uRenW : dispW;
        const uint32_t renH  = uRenH > 0 ? uRenH : dispH;
        std::snprintf(part, sizeof(part), "%ux%u-%ux%u", renW, renH, dispW, dispH);
        pushSeg(part, part);
    }
    if (cfg.hudShowBrand || segCount == 0) {
        std::snprintf(part, sizeof(part), "[Insert] %s", Tr(StrId::MiniHudMenuHint));
        pushSeg(part, part);
    }

    ImGui::SetNextWindowPos(ImVec2(14.0f, 14.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(cfg.theme == core::UiTheme::Light ? 0.88f : 0.78f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * hScale, 5.5f * hScale));

    constexpr ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoMove;

    if (ImGui::Begin("##SeivelunMiniHud", nullptr, flags)) {
        ImGui::SetWindowFontScale(hScale);
        const float sepW = ImGui::CalcTextSize(" | ").x;
        float curX = ImGui::GetCursorPosX();
        for (int i = 0; i < segCount; ++i) {
            if (i > 0) {
                ImGui::SameLine(curX, 0.0f);
                ImGui::TextDisabled(" | ");
                curX += sepW;
                ImGui::SameLine(curX, 0.0f);
            }
            const float refW = std::max(ImGui::CalcTextSize(segs[i].widthRef).x,
                                        ImGui::CalcTextSize(segs[i].text).x);
            ImGui::TextUnformatted(segs[i].text);
            curX += refW;
        }
        // Reserve exact fixed right edge so window width stays 100% locked across digit changes
        ImGui::SameLine(curX, 0.0f);
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void Overlay::DrawMainWindow() {
    const auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);

    ImGui::SetNextWindowPos(ImVec2(24.0f, 56.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(530.0f * s, 690.0f * s), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(430.0f * s, 400.0f * s), ImVec2(1100.0f, 1280.0f));

    const bool wasVisible = m_visible;
    if (!ImGui::Begin(Tr(StrId::WindowTitle), &m_visible)) {
        ImGui::End();
        if (wasVisible && !m_visible && !IsVisible()) {
            hooks::D3D11Hook::Get().OnOverlayVisibilityChanged(false);
        }
        return;
    }

    ImGui::SetWindowFontScale(s);

    // Compact live telemetry strip at top of framework window
    {
        const auto& stats = hooks::FpsUnlocker::Get().GetStats();
        const auto uStatus = upscaler::P5SUpscalePipeline::Get().GetStatus();
        const auto& gpu = hooks::D3D11Hook::Get().GetGraphicsInfo();
        const uint32_t dw = gpu.backBufferWidth > 0 ? gpu.backBufferWidth : uStatus.displayWidth;
        const uint32_t dh = gpu.backBufferHeight > 0 ? gpu.backBufferHeight : uStatus.displayHeight;

        ImGui::TextDisabled("%.1f FPS (1%%Low %.1f)  |  %ux%u  |  %s",
                            stats.avgFps, stats.onePercentLowFps,
                            dw, dh,
                            uStatus.activeProvider.c_str());
        ImGui::Separator();
    }

    // Compact footer space (Save button + toast + language)
    const float footerH = ImGui::GetFrameHeightWithSpacing() + (12.0f * s);
    ImGui::BeginChild("##SeivelunBranchScroll", ImVec2(0.0f, -footerH), false);

    if (ImGui::CollapsingHeader(Tr(StrId::BranchFps), ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Indent(6.0f * s);
        DrawFpsBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    if (ImGui::CollapsingHeader(Tr(StrId::BranchUpscaler))) {
        ImGui::Indent(6.0f * s);
        DrawUpscalerBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    if (ImGui::CollapsingHeader(Tr(StrId::BranchDisplay))) {
        ImGui::Indent(6.0f * s);
        DrawDisplayBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    if (ImGui::CollapsingHeader(Tr(StrId::BranchBattleUi))) {
        ImGui::Indent(6.0f * s);
        DrawBattleUiBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    if (ImGui::CollapsingHeader(Tr(StrId::BranchMods))) {
        ImGui::Indent(6.0f * s);
        DrawModsBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    if (ImGui::CollapsingHeader(Tr(StrId::BranchSettings))) {
        ImGui::Indent(6.0f * s);
        DrawSettingsBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    if (ImGui::CollapsingHeader(Tr(StrId::BranchHelp))) {
        ImGui::Indent(6.0f * s);
        DrawHelpBranch();
        ImGui::Unindent(6.0f * s);
        ImGui::Spacing();
    }

    ImGui::EndChild();

    // Persistent Compact Footer
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Button, sem.primaryBtn);
    ImGui::PushStyleColor(ImGuiCol_Text, sem.primaryBtnText);
    if (ImGui::Button(Tr(StrId::BtnSaveConfig), ImVec2(138.0f * s, 0.0f))) {
        if (core::ConfigManager::Save()) {
            m_savedToastUntil = ImGui::GetTime() + 2.5;
        }
    }
    ImGui::PopStyleColor(2);

    if (ImGui::GetTime() < m_savedToastUntil) {
        ImGui::SameLine();
        ImGui::TextColored(sem.ok, "%s", Tr(StrId::MsgSaved));
    }

    ImGui::SameLine();
    const char* langName = GetLanguageNativeName(GetActiveLanguage());
    const float rightX = ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(langName).x;
    if (rightX > ImGui::GetCursorPosX() + 10.0f) {
        ImGui::SetCursorPosX(rightX);
    }
    ImGui::TextDisabled("%s", langName);

    ImGui::End();
    if (wasVisible && !m_visible && !IsVisible()) {
        hooks::D3D11Hook::Get().OnOverlayVisibilityChanged(false);
    }
}

void Overlay::DrawHelpBranch() {
    const auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);

    // Author Profile Card: rounded Frenda avatar on the left, author credit + links + email on the right
    if (m_avatarSrv) {
        const float avatarSize = 86.0f * s;
        const float rounding = 8.0f * s;
        const ImVec2 pMin = ImGui::GetCursorScreenPos();
        const ImVec2 pMax(pMin.x + avatarSize, pMin.y + avatarSize);

        ImGui::Dummy(ImVec2(avatarSize, avatarSize));

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImTextureID texId = static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(m_avatarSrv.Get()));
        dl->AddImageRounded(texId, pMin, pMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32_WHITE, rounding);

        const ImU32 borderCol = ImGui::GetColorU32(
            cfg.theme == core::UiTheme::Frenda ? ImVec4(0.08f, 0.84f, 0.76f, 0.90f)
                                               : ImGui::GetStyleColorVec4(ImGuiCol_Border));
        dl->AddRect(pMin, pMax, borderCol, rounding, 0, 1.5f * s);

        ImGui::SameLine(0.0f, 12.0f * s);
    }

    ImGui::BeginGroup();
    {
        ImGui::Text("%s", Tr(StrId::AuthorCredit));
        ImGui::SameLine();
        ImGui::TextDisabled("v%s", SEIVELUN_VERSION);

        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Button, sem.linkBtn);
        if (cfg.theme == core::UiTheme::Light) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::Button(Tr(StrId::BtnBilibili))) {
            OpenExternalUrl(kAuthorBilibiliUrl);
        }
        ImGui::SameLine();
        if (ImGui::Button(Tr(StrId::BtnYouTube))) {
            OpenExternalUrl(kAuthorYouTubeUrl);
        }
        if (cfg.theme == core::UiTheme::Light) {
            ImGui::PopStyleColor();
        }
        ImGui::PopStyleColor();

        ImGui::Spacing();

        if (ImGui::Button(Tr(StrId::FeedbackEmailLabel))) {
            ImGui::SetClipboardText(kAuthorEmail);
            m_emailCopiedToastUntil = ImGui::GetTime() + 2.5;
        }
        if (ImGui::GetTime() < m_emailCopiedToastUntil) {
            ImGui::SameLine();
            ImGui::TextColored(sem.ok, "%s", Tr(StrId::MsgEmailCopied));
        }
    }
    ImGui::EndGroup();

    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(StrId::FeedbackNote));
    ImGui::PopTextWrapPos();

    ImGui::Separator();
    ImGui::Text("%s", Tr(StrId::LabelHotkeyList));
    ImGui::TextDisabled("%s", Tr(StrId::HotkeyInsertDesc));
    ImGui::TextDisabled("%s", Tr(StrId::HotkeyHomeDesc));
    ImGui::TextDisabled("%s", Tr(StrId::HotkeyF8Desc));
    ImGui::TextDisabled("%s", Tr(StrId::HotkeyF9Desc));
    ImGui::TextDisabled("%s", Tr(StrId::HotkeyF10Desc));
    ImGui::TextDisabled("%s", Tr(StrId::HotkeyF11Desc));
}

void Overlay::DrawFpsBranch() {
    auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);
    auto& unlocker = hooks::FpsUnlocker::Get();
    const auto& stats = unlocker.GetStats();
    const auto hfStatus = hooks::P5SHighFpsEngine::Get().GetStatus();

    const char* modeStr = Tr(!hfStatus.active ? StrId::ModeNative60 : StrId::ModeHighFpsLock);

    ImGui::Text(Tr(StrId::FpsTelemetryFmt),
                stats.avgFps, stats.onePercentLowFps, hfStatus.effectiveSpeed, modeStr);
    ImGui::Text(Tr(StrId::FrameTimeFmt),
                stats.currentFrameTimeMs, stats.minFrameTimeMs, stats.maxFrameTimeMs);

    ImGui::PlotLines(
        "##FrameTimePlot",
        stats.frameTimeHistory.data(),
        static_cast<int>(stats.frameTimeHistory.size()),
        static_cast<int>(stats.historyIndex),
        "Frametime (ms)",
        0.0f,
        25.0f,
        ImVec2(-1.0f, 54.0f * s)
    );

    ImGui::Text("%s", Tr(StrId::TargetFpsLabel));
    auto presetBtn = [&](const char* label, int fps, bool experimental) {
        const bool selected = (cfg.targetFps == fps);
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, experimental ? sem.expBtnActive : sem.activeBtn);
            ImGui::PushStyleColor(ImGuiCol_Text, sem.activeBtnText);
        }
        if (ImGui::Button(label, ImVec2(86.0f * s, 27.0f * s))) {
            unlocker.SetTargetFps(fps);
        }
        if (selected) {
            ImGui::PopStyleColor(2);
        }
    };

    // Row 1: Verified zero-VFX-drop 30-multiple tiers
    presetBtn("60 FPS",  60,  false); ImGui::SameLine();
    presetBtn("90 FPS",  90,  false); ImGui::SameLine();
    presetBtn("120 FPS", 120, false); ImGui::SameLine();
    presetBtn("180 FPS", 180, false); ImGui::SameLine();
    presetBtn("240 FPS", 240, false);

    // Row 2: Experimental non-30x refresh-rate tiers (72 / 144 / 150 / 165)
    ImGui::Spacing();
    ImGui::TextColored(sem.warn, "%s", Tr(StrId::ExperimentalFpsLabel));
    presetBtn("72 FPS",  72,  true); ImGui::SameLine();
    presetBtn("144 FPS", 144, true); ImGui::SameLine();
    presetBtn("150 FPS", 150, true); ImGui::SameLine();
    presetBtn("165 FPS", 165, true);

    ImGui::Spacing();
    if (ImGui::Checkbox(Tr(StrId::ChkEnableHighFps), &cfg.fpsEnabled)) {
        if (cfg.fpsEnabled) {
            unlocker.SetTargetFps(cfg.targetFps);
        } else {
            unlocker.ResetFrameStatsHistory();
            if (hooks::P5SHighFpsEngine::Get().GetStatus().initialized) {
                hooks::P5SHighFpsEngine::Get().SetEnabled(false, 60);
            }
        }
    }
    if (ImGui::Checkbox(Tr(StrId::ChkFlatLinePacer), &cfg.useHighPrecisionLimiter)) {
        hooks::P5SHighFpsEngine::Get().SetExternalPacerActive(cfg.useHighPrecisionLimiter);
        unlocker.ResetFrameStatsHistory();
    }
    ImGui::Checkbox(Tr(StrId::ChkForceDisableVsync), &cfg.forceDisableVsync);

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(sem.warn, "%s", Tr(StrId::WarnExternalLimiter));
    ImGui::PopTextWrapPos();

    if (ImGui::Button(Tr(StrId::BtnCpuAffinity))) {
        unlocker.ApplyCpuAffinityFix();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", Tr(StrId::HotkeysFpsHint));

    if (ImGui::TreeNode(Tr(StrId::NodeEngineStatus))) {
        DrawDiagnosticsSubSection();
        ImGui::TreePop();
    }
}

void Overlay::DrawUpscalerBranch() {
    auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);
    const auto& gpu = hooks::D3D11Hook::Get().GetGraphicsInfo();
    auto& pipeline = upscaler::P5SUpscalePipeline::Get();
    auto& rsCtrl = hooks::P5SRenderScaleController::Get();
    const auto uStatus = pipeline.GetStatus();
    const auto rsState = rsCtrl.ReadLiveState();

    const uint32_t dispW = gpu.backBufferWidth > 0 ? gpu.backBufferWidth : uStatus.displayWidth;
    const uint32_t dispH = gpu.backBufferHeight > 0 ? gpu.backBufferHeight : uStatus.displayHeight;

    char vramBuf[48] = {};
    if (gpu.dedicatedVideoMemoryMB >= 1024ULL) {
        const double vramGB = static_cast<double>(gpu.dedicatedVideoMemoryMB) / 1024.0;
        std::snprintf(vramBuf, sizeof(vramBuf), "%.1f GB / %llu MB",
                      vramGB, static_cast<unsigned long long>(gpu.dedicatedVideoMemoryMB));
    } else {
        std::snprintf(vramBuf, sizeof(vramBuf), "%llu MB",
                      static_cast<unsigned long long>(gpu.dedicatedVideoMemoryMB));
    }
    ImGui::Text(Tr(StrId::GpuInfoFmt),
                gpu.adapterName.c_str(),
                vramBuf,
                dispW, dispH);

    const bool statusGood = uStatus.activeThisFrame ||
                            (cfg.upscalerBackend == core::UpscalerBackend::None && rsState.savedTenths >= 10);
    if (uStatus.activeThisFrame) {
        ImGui::TextColored(
            sem.ok,
            Tr(StrId::PipelineInfoActiveFmt),
            uStatus.renderWidth, uStatus.renderHeight,
            dispW, dispH,
            uStatus.statusText.c_str(),
            uStatus.activeProvider.c_str()
        );
    } else {
        ImGui::TextColored(
            statusGood ? sem.ok : sem.warn,
            Tr(StrId::PipelineInfoPlainFmt),
            uStatus.renderWidth, uStatus.renderHeight,
            dispW, dispH,
            uStatus.statusText.c_str()
        );
    }

    const char* backends[] = {
        Tr(StrId::BackendOff),
        Tr(StrId::BackendDlss),
        Tr(StrId::BackendFsr4),
        Tr(StrId::BackendXess)
    };
    int backendIdx = static_cast<int>(cfg.upscalerBackend);
    if (backendIdx < 0 || backendIdx >= IM_ARRAYSIZE(backends)) backendIdx = 0;
    if (ImGui::Combo(Tr(StrId::LabelUpscalerBackend), &backendIdx, backends, IM_ARRAYSIZE(backends))) {
        cfg.upscalerBackend = static_cast<core::UpscalerBackend>(backendIdx);
        core::LogInfo("[Overlay] User selected Upscaler Backend -> %d", backendIdx);
        pipeline.RequestHistoryReset();
        core::ConfigManager::Save();
    }

    if (cfg.upscalerBackend == core::UpscalerBackend::DLSS) {
        const char* dlssPresets[] = {
            Tr(StrId::DlssPresetAuto),
            Tr(StrId::DlssPresetFastCnn),
            Tr(StrId::DlssPresetTransformerK),
            Tr(StrId::DlssPresetTransformerM)
        };
        int presetIdx = static_cast<int>(cfg.dlssPreset);
        if (presetIdx < 0 || presetIdx >= IM_ARRAYSIZE(dlssPresets)) presetIdx = 0;
        if (ImGui::Combo(Tr(StrId::LabelDlssPreset), &presetIdx, dlssPresets, IM_ARRAYSIZE(dlssPresets))) {
            cfg.dlssPreset = static_cast<core::DlssModelPreset>(presetIdx);
            pipeline.RequestHistoryReset();
        }
        if (uStatus.dlssDrsOverridden) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(sem.warn,
                               Tr(StrId::WarnDlssDrsOverride),
                               uStatus.dlssDrsOverrideLabel.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    constexpr std::array<core::UpscalerQuality, 7> kQualityOrder = {
        core::UpscalerQuality::SuperSample20,
        core::UpscalerQuality::SuperSample15,
        core::UpscalerQuality::NativeAA,
        core::UpscalerQuality::UltraQuality,
        core::UpscalerQuality::Quality,
        core::UpscalerQuality::Balanced,
        core::UpscalerQuality::Performance,
    };

    std::array<std::string, 7> labels;
    const char* labelPtrs[7] = {};
    for (size_t i = 0; i < kQualityOrder.size(); ++i) {
        labels[i] = FormatLocalizedQualityPreset(kQualityOrder[i], dispW, dispH, cfg.upscalerBackend);
        labelPtrs[i] = labels[i].c_str();
    }

    auto applyUnifiedPreset = [&](core::UpscalerQuality q) {
        cfg.upscalerQuality = q;
        const uint32_t tenths = hooks::P5SRenderScaleController::TenthsForQualityPreset(q, dispW, dispH);
        if (rsState.supported) {
            rsCtrl.ApplyHotSwitch(tenths, true);
        } else {
            pipeline.RequestHistoryReset();
        }
        core::ConfigManager::Save();
    };

    int qualityIdx = static_cast<int>(cfg.upscalerQuality);
    if (qualityIdx < 0 || qualityIdx >= static_cast<int>(kQualityOrder.size())) {
        qualityIdx = static_cast<int>(core::UpscalerQuality::Quality);
    }
    if (ImGui::Combo(Tr(StrId::LabelQualityScale), &qualityIdx, labelPtrs, IM_ARRAYSIZE(labelPtrs))) {
        applyUnifiedPreset(kQualityOrder[static_cast<size_t>(qualityIdx)]);
    }

    if (rsState.supported) {
        const uint32_t activeTenths = rsState.savedTenths;
        const float pw = 104.0f * s;
        const float ph = 26.0f * s;
        auto scalePill = [&](const char* label, core::UpscalerQuality q) {
            const uint32_t t = hooks::P5SRenderScaleController::TenthsForQualityPreset(q, dispW, dispH);
            const bool selected = (activeTenths == t);
            if (selected) {
                ImGui::PushStyleColor(ImGuiCol_Button, sem.activeBtn);
                ImGui::PushStyleColor(ImGuiCol_Text, sem.activeBtnText);
            }
            if (ImGui::Button(label, ImVec2(pw, ph))) {
                applyUnifiedPreset(q);
            }
            if (selected) {
                ImGui::PopStyleColor(2);
            }
        };

        scalePill(Tr(StrId::PillPerf),  core::UpscalerQuality::Performance);  ImGui::SameLine();
        scalePill(Tr(StrId::PillBal),   core::UpscalerQuality::Balanced);     ImGui::SameLine();
        scalePill(Tr(StrId::PillQual),  core::UpscalerQuality::Quality);      ImGui::SameLine();
        scalePill(Tr(StrId::PillUltra), core::UpscalerQuality::UltraQuality);

        const char* nativeLabel = Tr(cfg.upscalerBackend == core::UpscalerBackend::DLSS ? StrId::PillDlaa : StrId::PillNativeAa);
        scalePill(nativeLabel,          core::UpscalerQuality::NativeAA);      ImGui::SameLine();
        scalePill(Tr(StrId::PillSs15),  core::UpscalerQuality::SuperSample15); ImGui::SameLine();
        scalePill(Tr(StrId::PillSs20),  core::UpscalerQuality::SuperSample20); ImGui::SameLine();

        const auto recQ = hooks::P5SRenderScaleController::RecommendedQualityForDisplay(dispW, dispH);
        if (ImGui::Button(Tr(StrId::PillAutoRec), ImVec2(pw, ph))) {
            applyUnifiedPreset(recQ);
        }

        const char* resClass = (dispH >= 1800) ? "4K" : (dispH >= 1300) ? "1440p" : "1080p";
        const std::string recLabel = FormatLocalizedQualityPreset(recQ, dispW, dispH, cfg.upscalerBackend);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled(Tr(StrId::HintAutoRecFmt), resClass, recLabel.c_str());
        ImGui::PopTextWrapPos();
    }

    SliderFloatWithControls("Sharpness", Tr(StrId::SliderSharpness), &cfg.upscalerSharpness, 0.0f, 1.0f, 0.05f, 0.25f, "%.2f", s);

    if (ImGui::Checkbox(Tr(StrId::ChkFullResMenu3D), &cfg.fullResMenu3D)) {
        rsCtrl.SetFullResMenu3DEnabled(cfg.fullResMenu3D);
    }
    if (ImGui::Checkbox(Tr(StrId::ChkForceDisableAaMb), &cfg.forceDisableAaAndMotionBlur)) {
        rsCtrl.SetForceDisableAaAndMotionBlur(cfg.forceDisableAaAndMotionBlur);
    }

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(StrId::HintGameAaBlur));
    ImGui::PopTextWrapPos();

    if (ImGui::TreeNode(Tr(StrId::NodeUpscalerAdvanced))) {
        if (ImGui::Checkbox(Tr(StrId::ChkHaltonJitter), &pipeline.EnableJitterFlag())) {
            cfg.enableJitter = pipeline.EnableJitterFlag();
            pipeline.RequestHistoryReset();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox(Tr(StrId::ChkFlipJitterSign), &pipeline.FlipJitterSignFlag())) {
            cfg.flipJitterSign = pipeline.FlipJitterSignFlag();
            pipeline.RequestHistoryReset();
        }
        if (ImGui::Checkbox(Tr(StrId::ChkCameraMv), &pipeline.EnableCameraMvFlag())) {
            cfg.enableCameraMv = pipeline.EnableCameraMvFlag();
            pipeline.RequestHistoryReset();
        }
        ImGui::SameLine();
        ImGui::Checkbox(Tr(StrId::ChkSplitCompare), &pipeline.SplitCompareFlag());
        ImGui::Checkbox(Tr(StrId::ChkResetEachFrame), &pipeline.ResetEachFrameFlag());

        if (rsState.supported) {
            static int customTenths = 0;
            if (customTenths < 5 || customTenths > 20) {
                customTenths = static_cast<int>(rsState.savedTenths);
            }
            char fmtBuf[64];
            std::snprintf(fmtBuf, sizeof(fmtBuf), Tr(StrId::SliderFineScaleFmt), customTenths, customTenths * 0.1f);
            SliderIntWithControls("FineScale", &customTenths, 5, 20, 1, 10, fmtBuf, 150.0f * s, s);
            ImGui::SameLine();
            if (ImGui::Button(Tr(StrId::BtnApplyFineScale))) {
                cfg.upscalerQuality = hooks::P5SRenderScaleController::QualityFromTenths(static_cast<uint32_t>(customTenths));
                rsCtrl.ApplyHotSwitch(static_cast<uint32_t>(customTenths), true);
                core::ConfigManager::Save();
            }
        }

        const auto traceStatus = hooks::D3D11PipelineTracer::Get().GetStatus();
        if (ImGui::Button(Tr(StrId::BtnCaptureFrame))) {
            hooks::D3D11PipelineTracer::Get().RequestCapture();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", traceStatus.summary.c_str());

        ImGui::TreePop();
    }
}

void Overlay::DrawDisplayBranch() {
    auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);
    auto& disp = hooks::P5SDisplayFeatures::Get();
    const auto st = disp.GetStatus();
    const auto& gpu = hooks::D3D11Hook::Get().GetGraphicsInfo();

    const uint32_t curW = gpu.backBufferWidth > 0 ? gpu.backBufferWidth : st.activeDisplayWidth;
    const uint32_t curH = gpu.backBufferHeight > 0 ? gpu.backBufferHeight : st.activeDisplayHeight;
    const float aspect = (curH > 0) ? (static_cast<float>(curW) / static_cast<float>(curH)) : (16.0f / 9.0f);

    ImGui::Text(Tr(StrId::DisplayCurrentFmt), curW, curH, aspect);
    char patchedBuf[64];
    if (st.customResPatched) {
        std::snprintf(patchedBuf, sizeof(patchedBuf), "%ux%u", st.patchedCustomWidth, st.patchedCustomHeight);
    } else {
        std::snprintf(patchedBuf, sizeof(patchedBuf), "Off");
    }
    ImGui::TextDisabled(Tr(StrId::DisplayDesktopFmt), st.desktopWidth, st.desktopHeight, patchedBuf);

    if (ImGui::Checkbox(Tr(StrId::ChkEnableCustomRes), &cfg.customResEnabled)) {
        disp.ApplyCustomResolution(cfg.customResEnabled, cfg.customResWidth, cfg.customResHeight, false);
    }

    if (cfg.customResEnabled) {
        ImGui::TextDisabled("%s", Tr(StrId::LabelResPresets));
        auto resPresetBtn = [&](const char* label, int w, int h) {
            const bool selected = (cfg.customResWidth == w && cfg.customResHeight == h);
            if (selected) {
                ImGui::PushStyleColor(ImGuiCol_Button, sem.activeBtn);
                ImGui::PushStyleColor(ImGuiCol_Text, sem.activeBtnText);
            }
            if (ImGui::Button(label)) {
                cfg.customResWidth = w;
                cfg.customResHeight = h;
            }
            if (selected) {
                ImGui::PopStyleColor(2);
            }
        };

        resPresetBtn(Tr(StrId::PresetAutoDesktop), 0, 0); ImGui::SameLine();
        resPresetBtn("2560x1080", 2560, 1080); ImGui::SameLine();
        resPresetBtn("3440x1440", 3440, 1440);
        resPresetBtn("3840x1600", 3840, 1600); ImGui::SameLine();
        resPresetBtn("5120x1440", 5120, 1440); ImGui::SameLine();
        resPresetBtn("2560x1600", 2560, 1600);

        ImGui::SetNextItemWidth(145.0f * s);
        ImGui::InputInt(Tr(StrId::LabelCustomWidth), &cfg.customResWidth, 10, 100);
        cfg.customResWidth = std::clamp(cfg.customResWidth, 0, 7680);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(145.0f * s);
        ImGui::InputInt(Tr(StrId::LabelCustomHeight), &cfg.customResHeight, 10, 100);
        cfg.customResHeight = std::clamp(cfg.customResHeight, 0, 4320);
        ImGui::SameLine();
        ImGui::PushID("ResReset");
        if (ImGui::Button(Tr(StrId::BtnReset))) {
            cfg.customResWidth = 0;
            cfg.customResHeight = 0;
        }
        ImGui::PopID();

        ImGui::PushStyleColor(ImGuiCol_Button, sem.primaryBtn);
        ImGui::PushStyleColor(ImGuiCol_Text, sem.primaryBtnText);
        if (ImGui::Button(Tr(StrId::BtnApplyCustomRes))) {
            if (disp.ApplyCustomResolution(true, cfg.customResWidth, cfg.customResHeight, true)) {
                core::ConfigManager::Save();
                m_resAppliedToastUntil = ImGui::GetTime() + 3.5;
            }
        }
        ImGui::PopStyleColor(2);
        if (ImGui::GetTime() < m_resAppliedToastUntil) {
            ImGui::SameLine();
            ImGui::TextColored(sem.ok, "%s", Tr(StrId::MsgResAppliedLive));
        }

        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", Tr(StrId::HintCustomResRestart));
        ImGui::PopTextWrapPos();
    }

    ImGui::Separator();
    ImGui::Checkbox(Tr(StrId::ChkUltrawideFixFov), &cfg.ultrawideFixFov);
    ImGui::BeginDisabled(!cfg.ultrawideFixFov);
    SliderFloatWithControls("ExtraFov", Tr(StrId::SliderExtraFov), &cfg.additionalFovDeg, -10.0f, 30.0f, 1.0f, 0.0f, "%+.1f deg", s);
    ImGui::EndDisabled();
    ImGui::Checkbox(Tr(StrId::ChkUltrawideFixUi), &cfg.ultrawideFixUi);

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(StrId::HintUltrawideLive));
    ImGui::PopTextWrapPos();

    const bool isNon169 = (std::fabs(aspect - (16.0f / 9.0f)) > 0.015f);
    ImGui::TextDisabled(Tr(StrId::StatusFovHookFmt),
                        st.fovHookActive ? "Active" : "Inactive",
                        (cfg.ultrawideFixUi && isNon169) ? "Active (16:9 Centered)" : "Standby (16:9 Native)");

    ImGui::Separator();
    if (ImGui::Checkbox(Tr(StrId::ChkHighResDynamicText), &cfg.highResDynamicText)) {
        core::ConfigManager::Save();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(StrId::HintHighResDynamicText));
    ImGui::PopTextWrapPos();

    const auto txtSt = hooks::P5SHighResText::Get().GetStatus();
    if (cfg.highResDynamicText && curH > 1080u && (txtSt.activeThisSession || txtSt.perElemUpgradedCount > 0u)) {
        ImGui::TextColored(sem.ok, Tr(StrId::StatusHighResTextActiveFmt),
                           txtSt.activeScale,
                           txtSt.sharedOrigW, txtSt.sharedOrigH,
                           txtSt.sharedHiW, txtSt.sharedHiH,
                           txtSt.perElemUpgradedCount);
    } else {
        ImGui::TextDisabled("%s", Tr(StrId::StatusHighResTextStandby));
    }
}

void Overlay::DrawBattleUiBranch() {
    auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    auto& disp = hooks::P5SDisplayFeatures::Get();
    const auto st = disp.GetStatus();

    if (!st.battleUiHookActive) {
        ImGui::TextColored(sem.warn, "%s", Tr(StrId::StatusBattleUiHookUnavailable));
        return;
    }

    // Master switch (controlled in real time via F11 or this checkbox)
    bool hide = cfg.hideBattleUi;
    if (ImGui::Checkbox(Tr(StrId::ChkHideBattleUi), &hide)) {
        disp.ToggleHideBattleUi();
    }

    if (cfg.hideBattleUi) {
        ImGui::TextColored(sem.warn, Tr(StrId::StatusBattleUiHiddenFmt), st.hiddenBattleUiCount);
    } else {
        ImGui::TextColored(sem.ok, "%s", Tr(StrId::StatusBattleUiVisible));
    }

    ImGui::Spacing();
    if (ImGui::Button(Tr(StrId::BtnHudSelectCore))) {
        cfg.battleHudMask = core::kHudMaskCoreBattle;
        disp.NotifyBattleHudMaskChanged();
    }
    ImGui::SameLine();
    if (ImGui::Button(Tr(StrId::BtnHudClearAll))) {
        cfg.battleHudMask = 0u;
        disp.NotifyBattleHudMaskChanged();
    }

    ImGui::TextDisabled("%s", Tr(StrId::LabelHudElements));

    auto hudCheck = [&](StrId labelId, core::BattleHudBit bit) {
        bool on = (cfg.battleHudMask & static_cast<uint32_t>(bit)) != 0u;
        if (ImGui::Checkbox(Tr(labelId), &on)) {
            if (on) cfg.battleHudMask |= static_cast<uint32_t>(bit);
            else    cfg.battleHudMask &= ~static_cast<uint32_t>(bit);
            disp.NotifyBattleHudMaskChanged();
        }
    };

    if (ImGui::BeginTable("##HudGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextColumn(); hudCheck(StrId::HudElPlayerHpSp,    core::kHudBitPlayerHpSp);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElBatonTouch,    core::kHudBitBatonTouch);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElMinimap,       core::kHudBitMinimap);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElMission,       core::kHudBitMission);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElLocation,      core::kHudBitLocation);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElKeyGuide,      core::kHudBitKeyGuide);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElEnemyBoss,     core::kHudBitEnemyBoss);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElDamageNumbers, core::kHudBitDamageNumbers);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElLockOnReticle, core::kHudBitLockOnReticle);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElPhantomMove,   core::kHudBitPhantomMove);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElAlertNavi,     core::kHudBitAlertNavi);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElDate,          core::kHudBitDate);
        ImGui::TableNextColumn(); hudCheck(StrId::HudElFinishers,     core::kHudBitFinishers);
        ImGui::EndTable();
    }

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(StrId::HintBattleUiSafe));
    ImGui::PopTextWrapPos();
}

void Overlay::DrawSettingsBranch() {
    auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);

    // 1. Language selector (8 official P5S languages + Windows OS auto-detect)
    const char* langs[] = {
        Tr(StrId::LangAuto),
        Tr(StrId::LangZhCN),
        Tr(StrId::LangEnUS),
        Tr(StrId::LangJaJP),
        Tr(StrId::LangKoKR),
        Tr(StrId::LangFrFR),
        Tr(StrId::LangItIT),
        Tr(StrId::LangDeDE),
        Tr(StrId::LangEsES)
    };
    int langIdx = static_cast<int>(cfg.language);
    if (langIdx < 0 || langIdx >= IM_ARRAYSIZE(langs)) langIdx = 0;
    if (ImGui::Combo(Tr(StrId::LabelLanguage), &langIdx, langs, IM_ARRAYSIZE(langs))) {
        cfg.language = static_cast<core::Language>(langIdx);
        core::LogInfo("[Settings] Language changed -> %s (Active=%s)",
                      core::ConfigManager::LanguageToString(cfg.language),
                      GetLanguageNativeName(GetActiveLanguage()));
    }
    ImGui::TextDisabled(Tr(StrId::DetectedSystemLangFmt), GetLanguageNativeName(DetectSystemLanguage()));

    // 2. UI Color Theme selector (Default / Light / Dark / Frenda)
    const char* themes[] = {
        Tr(StrId::ThemeDefault),
        Tr(StrId::ThemeLight),
        Tr(StrId::ThemeDark),
        Tr(StrId::ThemeFrenda)
    };
    int themeIdx = static_cast<int>(cfg.theme);
    if (themeIdx < 0 || themeIdx >= IM_ARRAYSIZE(themes)) themeIdx = 0;
    if (ImGui::Combo(Tr(StrId::LabelTheme), &themeIdx, themes, IM_ARRAYSIZE(themes))) {
        cfg.theme = static_cast<core::UiTheme>(themeIdx);
        ApplyTheme(cfg.theme);
        core::LogInfo("[Settings] UI Theme changed -> %s", core::ConfigManager::ThemeToString(cfg.theme));
    }

    // 3. Independent Size Sliders with [-], [+], and Reset (Framework Window vs Top-Left FPS Monitor Strip)
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);
    SliderFloatWithControls("UiScale",  Tr(StrId::SliderUiScale),  &cfg.uiScale,  0.75f, 1.60f, 0.05f, 1.00f, "%.2fx", s);
    SliderFloatWithControls("HudScale", Tr(StrId::SliderHudScale), &cfg.hudScale, 0.75f, 1.80f, 0.05f, 1.00f, "%.2fx", s);

    // 4. Top-Left FPS Monitor Strip customization
    ImGui::Separator();
    ImGui::Checkbox(Tr(StrId::ChkShowMiniHud), &cfg.showMiniHud);
    ImGui::TextDisabled("%s", Tr(StrId::LabelHudItems));
    if (ImGui::BeginTable("##MiniHudItemsGrid", 3, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextColumn(); ImGui::Checkbox(Tr(StrId::ChkHudShowBrand),      &cfg.hudShowBrand);
        ImGui::TableNextColumn(); ImGui::Checkbox(Tr(StrId::ChkHudShowFps),        &cfg.hudShowFps);
        ImGui::TableNextColumn(); ImGui::Checkbox(Tr(StrId::ChkHudShowLow),        &cfg.hudShowLow);
        ImGui::TableNextColumn(); ImGui::Checkbox(Tr(StrId::ChkHudShowFrametime),  &cfg.hudShowFrametime);
        ImGui::TableNextColumn(); ImGui::Checkbox(Tr(StrId::ChkHudShowUpscaler),   &cfg.hudShowUpscaler);
        ImGui::TableNextColumn(); ImGui::Checkbox(Tr(StrId::ChkHudShowResolution), &cfg.hudShowResolution);
        ImGui::EndTable();
    }

    ImGui::Separator();
    ImGui::Checkbox(Tr(StrId::ChkShowOverlayOnStartup), &cfg.showOverlayOnStartup);
    ImGui::Checkbox(Tr(StrId::ChkEnableLogging), &cfg.enableLogging);

    ImGui::Separator();
    const std::string cfgPathUtf8 = core::ConfigManager::GetConfigPath().string();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled(Tr(StrId::LabelConfigPathFmt), cfgPathUtf8.c_str());
    ImGui::PopTextWrapPos();

    if (ImGui::Button(Tr(StrId::BtnResetDefaults))) {
        core::ConfigManager::ResetToDefaults();
        ApplyTheme(core::ConfigManager::Get().theme);
        hooks::FpsUnlocker::Get().SetTargetFps(core::ConfigManager::Get().targetFps);
        hooks::P5SRenderScaleController::Get().SetFullResMenu3DEnabled(core::ConfigManager::Get().fullResMenu3D);
        hooks::P5SRenderScaleController::Get().SetForceDisableAaAndMotionBlur(core::ConfigManager::Get().forceDisableAaAndMotionBlur);
        hooks::P5SDisplayFeatures::Get().NotifyBattleHudMaskChanged();
        mods::TextureOverrideEngine::Get().SetDumpEnabled(core::ConfigManager::Get().dumpTextures);
        mods::ModManager::Get().RescanAndRebuild();
        m_resetToastUntil = ImGui::GetTime() + 2.5;
    }
    if (ImGui::GetTime() < m_resetToastUntil) {
        ImGui::SameLine();
        ImGui::TextColored(sem.ok, "%s", Tr(StrId::MsgResetDone));
    }
}

void Overlay::DrawModsBranch() {
    auto& cfg = core::ConfigManager::Get();
    const auto sem = GetSemanticColors(cfg.theme);
    const float s = std::clamp(cfg.uiScale, 0.75f, 1.60f);

    if (ImGui::Checkbox(Tr(StrId::ChkEnableModLoader), &cfg.enableModLoader)) {
        mods::ModManager::Get().RescanAndRebuild();
    }

    const auto summary = mods::ModManager::Get().GetSummaryStats();
    const auto texStats = mods::TextureOverrideEngine::Get().GetStats();
    const auto rdbStats = mods::RdbLooseLoader::Get().GetStats();

    ImGui::TextDisabled(Tr(StrId::ModsSummaryFmt),
                        summary.totalMods,
                        summary.enabledMods,
                        summary.indexedTextures,
                        summary.indexedRdbFiles);

    const double extraVramMB = static_cast<double>(texStats.extraVramBytes) / (1024.0 * 1024.0);
    if (texStats.overrideHitCount > 0 || rdbStats.rdbRedirectHits > 0) {
        ImGui::TextColored(sem.ok,
                           Tr(StrId::ModsRuntimeStatsFmt),
                           static_cast<unsigned long long>(texStats.overrideHitCount),
                           extraVramMB,
                           static_cast<unsigned long long>(rdbStats.rdbRedirectHits));
    } else {
        ImGui::TextDisabled(Tr(StrId::ModsRuntimeStatsFmt),
                            static_cast<unsigned long long>(texStats.overrideHitCount),
                            extraVramMB,
                            static_cast<unsigned long long>(rdbStats.rdbRedirectHits));
    }

    if (ImGui::Button(Tr(StrId::BtnRescanMods))) {
        mods::ModManager::Get().RescanAndRebuild();
        m_modsRescannedToastUntil = ImGui::GetTime() + 2.5;
    }
    ImGui::SameLine();
    if (ImGui::Button(Tr(StrId::BtnOpenModsDir))) {
        const auto dir = mods::ModManager::Get().GetModsDirectory();
        ShellExecuteW(nullptr, L"open", dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (ImGui::GetTime() < m_modsRescannedToastUntil) {
        ImGui::SameLine();
        ImGui::TextColored(sem.ok, "%s", Tr(StrId::MsgModsRescanned));
    }

    ImGui::Separator();

    const auto modList = mods::ModManager::Get().GetModsSnapshot();
    if (modList.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", Tr(StrId::ModsEmptyHint));
        ImGui::PopTextWrapPos();
    } else {
        for (size_t i = 0; i < modList.size(); ++i) {
            const auto& m = modList[i];
            ImGui::PushID(static_cast<int>(i));

            bool en = m.enabled;
            ImGui::BeginDisabled(!m.compatible);
            if (ImGui::Checkbox(m.displayName.c_str(), &en)) {
                mods::ModManager::Get().SetModEnabled(m.folderName, en);
            }
            ImGui::EndDisabled();

            ImGui::Indent(22.0f * s);
            if (!m.compatible) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(sem.err, "Incompatible: %s", m.incompatReason.c_str());
                ImGui::PopTextWrapPos();
            }
            ImGui::TextDisabled(Tr(StrId::ModMetaFmt),
                                m.version.c_str(),
                                m.author.c_str(),
                                m.priority);
            if (!m.description.empty()) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(m.description.c_str());
                ImGui::PopTextWrapPos();
            }
            ImGui::TextDisabled(Tr(StrId::ModAssetsFmt),
                                m.textureFileCount,
                                m.rdbFileCount,
                                m.folderName.c_str());
            if (!m.pluginFileName.empty()) {
                const auto pStatus = mods::PluginManager::Get().GetPluginStatus(m.folderName);
                if (pStatus.faulted) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(sem.err,
                                       "Plugin DLL: %s [Faulted: 0x%08X @ %s]",
                                       m.pluginFileName.c_str(),
                                       pStatus.faultCode,
                                       pStatus.faultSite.c_str());
                    ImGui::PopTextWrapPos();
                } else {
                    ImGui::TextColored(pStatus.loaded ? sem.ok : sem.warn,
                                       "Plugin DLL: %s [%s]",
                                       m.pluginFileName.c_str(),
                                       pStatus.loaded ? "Active" : "Inactive");
                    if (pStatus.loaded) {
                        ImGui::Spacing();
                        mods::PluginManager::Get().DrawPluginMenuSection(m.folderName, s);
                    }
                }
            }
            ImGui::Unindent(22.0f * s);

            if (i + 1 < modList.size()) {
                ImGui::Spacing();
            }
            ImGui::PopID();
        }
    }

    ImGui::Separator();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(StrId::ModsRestartHint));
    ImGui::PopTextWrapPos();

    if (ImGui::Checkbox(Tr(StrId::ChkDevDumpTextures), &cfg.dumpTextures)) {
        mods::TextureOverrideEngine::Get().SetDumpEnabled(cfg.dumpTextures);
    }
    ImGui::TextDisabled(Tr(StrId::DevDumpStatusFmt),
                        static_cast<unsigned long long>(texStats.totalHashedTextures),
                        static_cast<unsigned long long>(texStats.dumpedCount),
                        rdbStats.rdbHookActive ? "OK" : "Fallback");
}

void Overlay::DrawDiagnosticsSubSection() {
    auto& unlocker = hooks::FpsUnlocker::Get();
    const auto& stats = unlocker.GetStats();
    const auto hfStatus = hooks::P5SHighFpsEngine::Get().GetStatus();
    const auto& report = unlocker.GetDiagnosticReport();
    const size_t candidateCount = report.float60Rvas.size() + report.floatInv60Rvas.size() + report.float1666Rvas.size();

    ImGui::Text(Tr(StrId::EngineStatusFmt),
                hfStatus.statusMessage.c_str(),
                static_cast<unsigned int>(hfStatus.verifiedStepSites));
    ImGui::TextDisabled(Tr(StrId::EngineMetricsFmt),
                        unlocker.GetActivePatchCount(),
                        candidateCount,
                        static_cast<unsigned long long>(stats.frameCount));

    if (ImGui::Button(Tr(StrId::BtnScanModule))) {
        unlocker.RunDiagnosticScan();
    }
    ImGui::SameLine();
    if (ImGui::Button(Tr(StrId::BtnReloadPatches))) {
        unlocker.ApplyConfiguredPatches();
    }
    ImGui::SameLine();
    if (ImGui::Button(Tr(StrId::BtnRevertPatches))) {
        unlocker.RevertAllPatches();
    }
}

} // namespace p5s::ui
