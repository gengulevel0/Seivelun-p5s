#include "upscaler/dlss_dx11_backend.hpp"
#include "core/logger.hpp"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#include <dxgi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace p5s::upscaler {

namespace {

// RFC-4122 GUID required by NVIDIA NGX driver for NVSDK_NGX_ENGINE_TYPE_CUSTOM
constexpr const char* kSeivelunNgxProjectId = "5e17e100-7a55-4f9b-9b65-aef10cbbbfde";

// Official NVIDIA NVAPI DRS ABI (dynamically loaded from nvapi64.dll on NVIDIA GPUs only)
constexpr uint32_t kNvApiUnicodeStringMax = 2048;
constexpr uint32_t kNvApiBinaryDataMax    = 4096;

#pragma pack(push, 8)
struct NvDrsBinarySetting {
    uint32_t valueLength;
    uint8_t  valueData[kNvApiBinaryDataMax];
};

struct NvDrsSettingV1 {
    uint32_t version;                               // MAKE_NVAPI_VERSION(NVDRS_SETTING_V1, 1) = 0x00013020
    uint16_t settingName[kNvApiUnicodeStringMax];
    uint32_t settingId;
    uint32_t settingType;                           // 0 = NVDRS_DWORD_TYPE
    uint32_t settingLocation;                       // 0 = NVDRS_CURRENT_PROFILE_LOCATION
    uint32_t isCurrentPredefined;                   // 0 = user-defined value
    uint32_t isPredefinedValid;
    union {
        uint32_t           u32PredefinedValue;
        NvDrsBinarySetting binaryPredefinedValue;
        uint16_t           wszPredefinedValue[kNvApiUnicodeStringMax];
    };
    union {
        uint32_t           u32CurrentValue;
        NvDrsBinarySetting binaryCurrentValue;
        uint16_t           wszCurrentValue[kNvApiUnicodeStringMax];
    };
};
#pragma pack(pop)

static_assert(sizeof(NvDrsSettingV1) == 12320, "NVDRS_SETTING_V1 layout mismatch");
constexpr uint32_t kNvDrsSettingVer1 = static_cast<uint32_t>(sizeof(NvDrsSettingV1)) | (1u << 16);
static_assert(kNvDrsSettingVer1 == 0x00013020u, "NVDRS_SETTING_VER1 mismatch");

// Disable NVIDIA App Global DLSS-SR overrides strictly on the "Persona 5 Strikers" DRS profile
// before NGX initializes, leaving Global Settings and all other games completely untouched.
// This prevents NVIDIA App Global Preset M (FP8 2nd-gen Transformer) from crushing RTX 20/30 FPS
// when P5S's per-program NVIDIA App entry is greyed out as "Unsupported".
bool ClearP5sNvDrsDlssOverride() {
    HMODULE hNvApi = GetModuleHandleW(L"nvapi64.dll");
    if (!hNvApi) {
        hNvApi = LoadLibraryW(L"nvapi64.dll");
    }
    if (!hNvApi) {
        core::LogWarn("[DLSS/DRS] nvapi64.dll not available; skipping per-app DRS override check.");
        return false;
    }

    using PfnQueryInterface    = void* (__cdecl*)(uint32_t);
    using PfnNvApiInitialize   = int (__cdecl*)();
    using PfnDrsCreateSession  = int (__cdecl*)(void** phSession);
    using PfnDrsLoadSettings   = int (__cdecl*)(void* hSession);
    using PfnDrsFindProfile    = int (__cdecl*)(void* hSession, uint16_t* profileName, void** phProfile);
    using PfnDrsGetSetting     = int (__cdecl*)(void* hSession, void* hProfile, uint32_t settingId, NvDrsSettingV1* pSetting);
    using PfnDrsSetSetting     = int (__cdecl*)(void* hSession, void* hProfile, NvDrsSettingV1* pSetting);
    using PfnDrsSaveSettings   = int (__cdecl*)(void* hSession);
    using PfnDrsDestroySession = int (__cdecl*)(void* hSession);

    auto pQuery = reinterpret_cast<PfnQueryInterface>(GetProcAddress(hNvApi, "nvapi_QueryInterface"));
    if (!pQuery) {
        core::LogWarn("[DLSS/DRS] nvapi_QueryInterface export not found.");
        return false;
    }

    auto pInitialize     = reinterpret_cast<PfnNvApiInitialize>(pQuery(0x0150E828u));
    auto pCreateSession  = reinterpret_cast<PfnDrsCreateSession>(pQuery(0x0694D52Eu));
    auto pLoadSettings   = reinterpret_cast<PfnDrsLoadSettings>(pQuery(0x375DBD6Bu));
    auto pFindProfile    = reinterpret_cast<PfnDrsFindProfile>(pQuery(0x7E4A9A0Bu));
    auto pGetSetting     = reinterpret_cast<PfnDrsGetSetting>(pQuery(0x73BF8338u));
    auto pSetSetting     = reinterpret_cast<PfnDrsSetSetting>(pQuery(0x577DD202u));
    auto pSaveSettings   = reinterpret_cast<PfnDrsSaveSettings>(pQuery(0xFCBC7E14u));
    auto pDestroySession = reinterpret_cast<PfnDrsDestroySession>(pQuery(0xDAD9CFF8u));

    if (!pInitialize || !pCreateSession || !pLoadSettings || !pFindProfile ||
        !pGetSetting || !pSetSetting || !pSaveSettings || !pDestroySession) {
        core::LogWarn("[DLSS/DRS] One or more NVAPI DRS functions could not be resolved.");
        return false;
    }

    const int initStatus = pInitialize();
    if (initStatus != 0) {
        core::LogWarn("[DLSS/DRS] NvAPI_Initialize returned %d", initStatus);
        return false;
    }

    void* hSession = nullptr;
    const int sessStatus = pCreateSession(&hSession);
    if (sessStatus != 0 || !hSession) {
        core::LogWarn("[DLSS/DRS] NvAPI_DRS_CreateSession failed (status=%d)", sessStatus);
        return false;
    }

    struct SessionGuard {
        void* h;
        PfnDrsDestroySession destroyFn;
        ~SessionGuard() { if (h && destroyFn) destroyFn(h); }
    } guard{ hSession, pDestroySession };

    const int loadStatus = pLoadSettings(hSession);
    if (loadStatus != 0) {
        core::LogWarn("[DLSS/DRS] NvAPI_DRS_LoadSettings failed (status=%d)", loadStatus);
        return false;
    }

    std::vector<uint16_t> profileName(kNvApiUnicodeStringMax, 0);
    constexpr const wchar_t* kP5sProfileName = L"Persona 5 Strikers";
    for (size_t i = 0; kP5sProfileName[i] != L'\0' && i + 1 < kNvApiUnicodeStringMax; ++i) {
        profileName[i] = static_cast<uint16_t>(kP5sProfileName[i]);
    }

    void* hProfile = nullptr;
    const int findStatus = pFindProfile(hSession, profileName.data(), &hProfile);
    if (findStatus != 0 || !hProfile) {
        core::LogWarn("[DLSS/DRS] Profile \"Persona 5 Strikers\" not found (status=%d)", findStatus);
        return false;
    }

    struct DrsKeySpec {
        uint32_t id;
        const char* name;
        bool alwaysPinZero;
    };
    constexpr DrsKeySpec kKeys[] = {
        { 0x10E41E01u, "NGX_DLSS_SR_OVERRIDE",               true  },
        { 0x10E41DF3u, "NGX_DLSS_SR_OVERRIDE_RENDER_PRESET", true  },
        { 0x10E41DF4u, "NGX_DLAA_OVERRIDE",                  false },
        { 0x10E41DF5u, "NGX_DLSS_SR_OVERRIDE_SCALING_RATIO", false },
    };

    auto setting = std::make_unique<NvDrsSettingV1>();
    int modifiedCount = 0;

    for (const auto& k : kKeys) {
        std::memset(setting.get(), 0, sizeof(NvDrsSettingV1));
        setting->version = kNvDrsSettingVer1;

        const int getSt = pGetSetting(hSession, hProfile, k.id, setting.get());
        const bool alreadyAppZero =
            (getSt == 0 && setting->settingLocation == 0 && setting->u32CurrentValue == 0);
        const bool activeNonZero = (getSt == 0 && setting->u32CurrentValue != 0);

        if (getSt == 0) {
            core::LogInfo("[DLSS/DRS] Read %s (0x%08X): val=0x%X, loc=%u, predef=%u",
                          k.name, k.id, setting->u32CurrentValue,
                          setting->settingLocation, setting->isCurrentPredefined);
        }

        if (alreadyAppZero) {
            continue;
        }
        if (!activeNonZero && !k.alwaysPinZero) {
            continue;
        }

        std::memset(setting.get(), 0, sizeof(NvDrsSettingV1));
        setting->version             = kNvDrsSettingVer1;
        setting->settingId           = k.id;
        setting->settingType         = 0; // NVDRS_DWORD_TYPE
        setting->settingLocation     = 0; // NVDRS_CURRENT_PROFILE_LOCATION
        setting->isCurrentPredefined = 0;
        setting->isPredefinedValid   = 0;
        setting->u32CurrentValue     = 0;

        const int setSt = pSetSetting(hSession, hProfile, setting.get());
        if (setSt == 0) {
            ++modifiedCount;
            core::LogInfo("[DLSS/DRS] Set \"Persona 5 Strikers\" %s (0x%08X) -> 0 (OK)", k.name, k.id);
        } else {
            core::LogWarn("[DLSS/DRS] Set \"Persona 5 Strikers\" %s (0x%08X) -> 0 failed (status=%d)",
                          k.name, k.id, setSt);
        }
    }

    if (modifiedCount > 0) {
        const int saveSt = pSaveSettings(hSession);
        if (saveSt == 0) {
            core::LogInfo("[DLSS/DRS] Saved P5S-only DRS profile (%d setting(s) cleared; Global Settings untouched).",
                          modifiedCount);
            return true;
        }
        core::LogWarn("[DLSS/DRS] NvAPI_DRS_SaveSettings failed (status=%d). DRS store may be read-only.", saveSt);
        return false;
    }

    core::LogInfo("[DLSS/DRS] P5S profile already clean (DLSS-SR driver overrides disabled on P5S).");
    return true;
}

std::atomic<bool> g_ngxSawDrsOverride{false};
std::atomic<char> g_ngxDrsPresetChar{'\0'};

void NVSDK_CONV NgxLogCallback(const char* message, NVSDK_NGX_Logging_Level level, NVSDK_NGX_Feature /*sourceComponent*/) {
    if (!message || !message[0]) return;
    if (const char* pos = std::strstr(message, "Using DRS Overridden Preset ")) {
        g_ngxSawDrsOverride.store(true, std::memory_order_relaxed);
        const char ch = pos[std::strlen("Using DRS Overridden Preset ")];
        if (ch >= 'A' && ch <= 'Z') {
            g_ngxDrsPresetChar.store(ch, std::memory_order_relaxed);
        }
    }
    // Keep Seivelun.log concise: log errors, overrides, preset selection, and version/arch info
    if (level <= NVSDK_NGX_LOGGING_LEVEL_ON) {
        const bool important =
            std::strstr(message, "error") != nullptr ||
            std::strstr(message, "ERROR") != nullptr ||
            std::strstr(message, "fail") != nullptr ||
            std::strstr(message, "Build v") != nullptr ||
            std::strstr(message, "m_gpuArch") != nullptr ||
            std::strstr(message, "DRS PROFILE FOUND") != nullptr ||
            std::strstr(message, "override enabled") != nullptr ||
            std::strstr(message, "Loaded from path") != nullptr ||
            (std::strstr(message, "NgxDltss") != nullptr && std::strstr(message, "Preset") != nullptr) ||
            std::strstr(message, "Using DRS Overridden Preset") != nullptr ||
            std::strstr(message, "Override Reported: ModelPreset") != nullptr;
        if (important) {
            std::string trimmed(message);
            while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
                trimmed.pop_back();
            }
            if (!trimmed.empty()) {
                core::LogInfo("[DLSS/NGX] %s", trimmed.c_str());
            }
        }
    }
}

bool QueryNvidiaAdapterInfo(ID3D11Device* device, std::string& outName, bool& outIsLegacyRtx) {
    outName.clear();
    outIsLegacyRtx = false;
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()))) ||
        FAILED(dxgiDev->GetAdapter(adapter.GetAddressOf()))) {
        return false;
    }
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(adapter->GetDesc(&desc))) return false;
    if (desc.VendorId != 0x10DE) return false;

    char utf8[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr);
    outName = utf8;

    // RTX 20 (Turing) and RTX 30 (Ampere) lack FP8 Tensor Cores, so DLSS 4 Transformer Preset K/M
    // costs ~2.5-3.5 ms at 1440p vs ~0.7 ms for CNN Preset E. Default Auto -> Preset E on 20/30 series!
    if (outName.find("RTX 20") != std::string::npos ||
        outName.find("RTX 30") != std::string::npos ||
        outName.find("TITAN RTX") != std::string::npos ||
        outName.find("RTX A") != std::string::npos) {
        outIsLegacyRtx = true;
    }
    return true;
}

unsigned int ResolveNgxRenderPreset(core::DlssModelPreset preset, bool isLegacyRtx, std::string& outLabel) {
    switch (preset) {
        case core::DlssModelPreset::FastCNN:
            outLabel = "CNN E (Fast)";
            return NVSDK_NGX_DLSS_Hint_Render_Preset_E;
        case core::DlssModelPreset::TransformerK:
            outLabel = "Transformer K (DLSS 4)";
            return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
        case core::DlssModelPreset::TransformerM:
            outLabel = "Transformer M (DLSS 4.5)";
            return NVSDK_NGX_DLSS_Hint_Render_Preset_M;
        case core::DlssModelPreset::Auto:
        default:
            if (isLegacyRtx) {
                outLabel = "Auto -> CNN E (RTX 20/30 Fast)";
                return NVSDK_NGX_DLSS_Hint_Render_Preset_E;
            }
            outLabel = "Auto -> Transformer K (DLSS 4)";
            return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
    }
}

NVSDK_NGX_PerfQuality_Value ToNgxQuality(core::UpscalerQuality q, uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH) {
    if (renderW >= displayW && renderH >= displayH) {
        return NVSDK_NGX_PerfQuality_Value_DLAA;
    }
    switch (q) {
        case core::UpscalerQuality::SuperSample20:
        case core::UpscalerQuality::SuperSample15:
        case core::UpscalerQuality::NativeAA:      return NVSDK_NGX_PerfQuality_Value_DLAA;
        case core::UpscalerQuality::UltraQuality:
        case core::UpscalerQuality::Quality:       return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        case core::UpscalerQuality::Balanced:      return NVSDK_NGX_PerfQuality_Value_Balanced;
        case core::UpscalerQuality::Performance:   return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    }
    return NVSDK_NGX_PerfQuality_Value_MaxQuality;
}

} // namespace

DlssDx11Backend::~DlssDx11Backend() {
    Shutdown();
}

bool DlssDx11Backend::CreateWorkTextures(ID3D11Device* device, uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH) {
    m_colorInUav.Reset(); m_colorIn.Reset();
    m_depthInUav.Reset(); m_depthIn.Reset();
    m_mvInUav.Reset();    m_mvIn.Reset();
    m_outputOut.Reset();

    auto makeTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& outTex, ComPtr<ID3D11UnorderedAccessView>* outUav) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateTexture2D(&td, nullptr, outTex.ReleaseAndGetAddressOf())) || !outTex) {
            return false;
        }
        if (outUav) {
            if (FAILED(device->CreateUnorderedAccessView(outTex.Get(), nullptr, outUav->ReleaseAndGetAddressOf()))) {
                return false;
            }
        }
        return true;
    };

    return makeTex(renderW, renderH, DXGI_FORMAT_R8G8B8A8_UNORM, m_colorIn, &m_colorInUav) &&
           makeTex(renderW, renderH, DXGI_FORMAT_R32_FLOAT, m_depthIn, &m_depthInUav) &&
           makeTex(renderW, renderH, DXGI_FORMAT_R16G16_FLOAT, m_mvIn, &m_mvInUav) &&
           makeTex(displayW, displayH, DXGI_FORMAT_R8G8B8A8_UNORM, m_outputOut, nullptr);
}

bool DlssDx11Backend::Initialize(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    const std::filesystem::path& moduleDir,
    uint32_t renderWidth,
    uint32_t renderHeight,
    uint32_t displayWidth,
    uint32_t displayHeight,
    core::UpscalerQuality quality,
    core::DlssModelPreset preset) {
    if (!device || !context || renderWidth == 0 || displayWidth == 0) {
        return false;
    }

    if (m_ready &&
        renderWidth == m_allocRenderW && renderHeight == m_allocRenderH &&
        displayWidth == m_allocDisplayW && displayHeight == m_allocDisplayH &&
        quality == m_allocQuality && preset == m_allocPreset) {
        return true;
    }

    std::string gpuName;
    if (!QueryNvidiaAdapterInfo(device, gpuName, m_isLegacyRtx)) {
        m_statusMessage = "NVIDIA RTX GPU required for DLSS (current GPU is non-NVIDIA)";
        return false;
    }

    m_device = device;

    if (!m_ngxInitialized) {
        // Clear any inherited NVIDIA App Global DLSS-SR override strictly on the
        // "Persona 5 Strikers" DRS profile before NGX reads DRS settings.
        static bool s_drsClearedOnce = false;
        if (!s_drsClearedOnce) {
            s_drsClearedOnce = true;
            ClearP5sNvDrsDlssOverride();
        }

        const std::wstring subDirW = (moduleDir / L"Seivelun").wstring();
        const std::wstring modDirW = moduleDir.wstring();
        const std::wstring parentDirW = moduleDir.has_parent_path() ? moduleDir.parent_path().wstring() : modDirW;
        const wchar_t* searchPaths[] = { subDirW.c_str(), modDirW.c_str(), parentDirW.c_str() };
        NVSDK_NGX_FeatureCommonInfo commonInfo{};
        commonInfo.PathListInfo.Path = searchPaths;
        commonInfo.PathListInfo.Length = 3;
        commonInfo.LoggingInfo.LoggingCallback = &NgxLogCallback;
        commonInfo.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
        commonInfo.LoggingInfo.DisableOtherLoggingSinks = true;

        NVSDK_NGX_Result res = NVSDK_NGX_D3D11_Init_with_ProjectID(
            kSeivelunNgxProjectId,
            NVSDK_NGX_ENGINE_TYPE_CUSTOM,
            "1.0",
            modDirW.c_str(),
            device,
            &commonInfo,
            NVSDK_NGX_Version_API
        );
        if (NVSDK_NGX_FAILED(res)) {
            m_statusMessage = "NVSDK_NGX_D3D11_Init failed (code=0x" +
                ([](uint32_t v) { char b[16]; std::snprintf(b, sizeof(b), "%08X", v); return std::string(b); })(static_cast<uint32_t>(res)) + ")";
            core::LogError("[DLSS] NGX D3D11 Init failed: 0x%08X", static_cast<unsigned int>(res));
            return false;
        }
        m_ngxInitialized = true;

        res = NVSDK_NGX_D3D11_GetCapabilityParameters(&m_ngxParams);
        if (NVSDK_NGX_FAILED(res) || !m_ngxParams) {
            m_statusMessage = "NVSDK_NGX_D3D11_GetCapabilityParameters failed";
            core::LogError("[DLSS] GetCapabilityParameters failed: 0x%08X", static_cast<unsigned int>(res));
            return false;
        }

        int dlssAvailable = 0;
        int needsDriver = 0;
        unsigned int minMaj = 0, minMin = 0;
        m_ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &dlssAvailable);
        m_ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
        m_ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &minMaj);
        m_ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minMin);
        core::LogInfo("[DLSS] NGX initialized! Available=%d, NeedsUpdatedDriver=%d (MinDriver=%u.%u)",
                      dlssAvailable, needsDriver, minMaj, minMin);
        if (!dlssAvailable) {
            m_statusMessage = needsDriver
                ? "DLSS requires newer NVIDIA Game Ready driver"
                : "DLSS not available on this GPU/driver (ensure nvngx_dlss.dll is present)";
            core::LogError("[DLSS] %s", m_statusMessage.c_str());
            return false;
        }
    }

    if (m_dlssFeature) {
        NVSDK_NGX_D3D11_ReleaseFeature(m_dlssFeature);
        m_dlssFeature = nullptr;
    }

    if (!CreateWorkTextures(device, renderWidth, renderHeight, displayWidth, displayHeight)) {
        m_statusMessage = "Failed to allocate DLSS DX11 working textures";
        return false;
    }

    // Configure requested DLSS model preset (Auto -> CNN Preset E on RTX 20/30 for 3x faster frame times;
    // Transformer Preset K on RTX 40/50) and free VRAM cleanly on hot-switch.
    std::string presetLabel;
    const unsigned int ngxPreset = ResolveNgxRenderPreset(preset, m_isLegacyRtx, presetLabel);
    g_ngxSawDrsOverride.store(false, std::memory_order_relaxed);
    g_ngxDrsPresetChar.store('\0', std::memory_order_relaxed);

    NVSDK_NGX_Parameter_SetI(m_ngxParams, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    NVSDK_NGX_Parameter_SetUI(m_ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, ngxPreset);
    NVSDK_NGX_Parameter_SetUI(m_ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, ngxPreset);
    NVSDK_NGX_Parameter_SetUI(m_ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, ngxPreset);
    NVSDK_NGX_Parameter_SetUI(m_ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, ngxPreset);

    const auto perfQuality = ToNgxQuality(quality, renderWidth, renderHeight, displayWidth, displayHeight);
    NVSDK_NGX_DLSS_Create_Params createParams{};
    createParams.Feature.InWidth = renderWidth;
    createParams.Feature.InHeight = renderHeight;
    createParams.Feature.InTargetWidth = displayWidth;
    createParams.Feature.InTargetHeight = displayHeight;
    createParams.Feature.InPerfQualityValue = perfQuality;
    createParams.InFeatureCreateFlags =
        NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
        NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
        NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;

    const NVSDK_NGX_Result res = NGX_D3D11_CREATE_DLSS_EXT(context, &m_dlssFeature, m_ngxParams, &createParams);
    if (NVSDK_NGX_FAILED(res) || !m_dlssFeature) {
        m_statusMessage = "NGX_D3D11_CREATE_DLSS_EXT failed (0x" +
            ([](uint32_t v) { char b[16]; std::snprintf(b, sizeof(b), "%08X", v); return std::string(b); })(static_cast<uint32_t>(res)) + ")";
        core::LogError("[DLSS] Create DLSS feature failed: 0x%08X (%ux%u -> %ux%u, pq=%d, preset=%u)",
                       static_cast<unsigned int>(res), renderWidth, renderHeight, displayWidth, displayHeight,
                       static_cast<int>(perfQuality), ngxPreset);
        return false;
    }

    m_drsOverrideDetected = g_ngxSawDrsOverride.load(std::memory_order_relaxed);
    const char drsCh = g_ngxDrsPresetChar.load(std::memory_order_relaxed);
    m_drsOverrideLabel = drsCh ? (std::string("Preset ") + drsCh) : "DRS Override";
    m_activePresetLabel = m_drsOverrideDetected ? (m_drsOverrideLabel + " (NVIDIA App)") : presetLabel;

    m_allocRenderW = renderWidth;
    m_allocRenderH = renderHeight;
    m_allocDisplayW = displayWidth;
    m_allocDisplayH = displayHeight;
    m_allocQuality = quality;
    m_allocPreset = preset;
    m_ready = true;
    m_statusMessage = "Active";
    core::LogInfo("[DLSS] Created DLSS DX11 feature (%ux%u -> %ux%u, GPU=%s, PerfQuality=%d, ReqPreset=%u, Active=%s)",
                  renderWidth, renderHeight, displayWidth, displayHeight,
                  gpuName.c_str(), static_cast<int>(perfQuality), ngxPreset, m_activePresetLabel.c_str());
    return true;
}

void DlssDx11Backend::Shutdown() {
    m_ready = false;
    if (m_dlssFeature) {
        NVSDK_NGX_D3D11_ReleaseFeature(m_dlssFeature);
        m_dlssFeature = nullptr;
    }
    if (m_ngxParams) {
        NVSDK_NGX_D3D11_DestroyParameters(m_ngxParams);
        m_ngxParams = nullptr;
    }
    if (m_ngxInitialized && m_device) {
        NVSDK_NGX_D3D11_Shutdown1(m_device);
        m_ngxInitialized = false;
    }
    m_colorInUav.Reset(); m_colorIn.Reset();
    m_depthInUav.Reset(); m_depthIn.Reset();
    m_mvInUav.Reset();    m_mvIn.Reset();
    m_outputOut.Reset();
    m_device = nullptr;
}

DlssSurfaces DlssDx11Backend::GetSurfaces() const {
    return {
        m_colorIn.Get(), m_colorInUav.Get(),
        m_depthIn.Get(), m_depthInUav.Get(),
        m_mvIn.Get(),    m_mvInUav.Get(),
        m_outputOut.Get()
    };
}

bool DlssDx11Backend::Evaluate(
    ID3D11DeviceContext* context,
    uint32_t renderWidth,
    uint32_t renderHeight,
    float jitterX,
    float jitterY,
    float frameTimeDeltaMs,
    float sharpness,
    bool resetHistory) {
    if (!m_ready || !m_dlssFeature || !m_ngxParams) {
        return false;
    }

    NVSDK_NGX_D3D11_DLSS_Eval_Params evalParams{};
    evalParams.Feature.pInColor = m_colorIn.Get();
    evalParams.Feature.pInOutput = m_outputOut.Get();
    evalParams.Feature.InSharpness = std::clamp(sharpness, 0.0f, 1.0f);
    evalParams.pInDepth = m_depthIn.Get();
    evalParams.pInMotionVectors = m_mvIn.Get();
    evalParams.InJitterOffsetX = jitterX;
    evalParams.InJitterOffsetY = jitterY;
    evalParams.InRenderSubrectDimensions = { renderWidth, renderHeight };
    evalParams.InReset = resetHistory ? 1 : 0;
    evalParams.InMVScaleX = static_cast<float>(renderWidth);
    evalParams.InMVScaleY = static_cast<float>(renderHeight);
    evalParams.InPreExposure = 1.0f;
    evalParams.InFrameTimeDeltaInMsec = std::clamp(frameTimeDeltaMs, 1.0f, 100.0f);

    const NVSDK_NGX_Result res = NGX_D3D11_EVALUATE_DLSS_EXT(context, m_dlssFeature, m_ngxParams, &evalParams);
    if (NVSDK_NGX_FAILED(res)) {
        core::LogError("[DLSS] Evaluate failed: 0x%08X", static_cast<unsigned int>(res));
        return false;
    }
    static uint64_t s_evalCount = 0;
    s_evalCount++;
    if (s_evalCount <= 3 || s_evalCount == 60) {
        core::LogInfo("[DLSS] Evaluate #%llu OK (%ux%u -> %ux%u, jitter=(%.3f, %.3f), dt=%.2fms)",
                      static_cast<unsigned long long>(s_evalCount),
                      renderWidth, renderHeight, m_allocDisplayW, m_allocDisplayH,
                      jitterX, jitterY, frameTimeDeltaMs);
    }
    return true;
}

} // namespace p5s::upscaler
