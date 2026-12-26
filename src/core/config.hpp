#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace p5s::core {

enum class Language {
    Auto = 0, // Auto-detect Windows UI language (ZH/EN/JA/KO/FR/IT/DE/ES)
    ZhCN = 1, // Simplified Chinese
    EnUS = 2, // English
    JaJP = 3, // Japanese
    KoKR = 4, // Korean
    FrFR = 5, // French
    ItIT = 6, // Italian
    DeDE = 7, // German
    EsES = 8  // Spanish (Spain)
};

enum class UiTheme {
    Default = 0, // Persona 5 Crimson Red (Original)
    Light   = 1, // Crisp Light / White
    Dark    = 2, // Pure Matte Black / Dark
    Frenda  = 3  // Frenda Seivelun (Cobalt Navy + Turquoise + Amber Gold)
};

enum class UpscalerBackend {
    None = 0,
    DLSS = 1,
    FSR4 = 2,
    XeSS = 3 // Intel XeSS 2.x DX12 (Experimental)
};

enum class UpscalerQuality {
    SuperSample20 = 0, // 2.0x SSAA + Native AA / DLAA
    SuperSample15 = 1, // 1.5x SSAA + Native AA / DLAA
    NativeAA      = 2, // 1.0x Native AA / DLAA
    UltraQuality  = 3, // 0.8x Ultra Quality
    Quality       = 4, // 0.7x Quality
    Balanced      = 5, // 0.6x Balanced
    Performance   = 6  // 0.5x Performance
};

enum class DlssModelPreset {
    Auto         = 0, // RTX 20/30 -> CNN Preset E (High FPS), RTX 40/50 -> Transformer Preset K
    FastCNN      = 1, // Preset E (Fastest CNN, best FPS on RTX 20/30)
    TransformerK = 2, // Preset K (DLSS 4 Transformer, best quality)
    TransformerM = 3  // Preset M (DLSS 4.5 Gen-2 Transformer)
};

// Granular bitmask for customizable Battle & Field HUD elements (toggled together via F11)
enum BattleHudBit : uint32_t {
    kHudBitPlayerHpSp    = 1u << 0,  // Party portraits + HP/SP gauges
    kHudBitBatonTouch    = 1u << 1,  // Baton Touch / Character switch prompts
    kHudBitMinimap       = 1u << 2,  // Right-side minimap
    kHudBitMission       = 1u << 3,  // Top-right mission goal & destination distance
    kHudBitLocation      = 1u << 4,  // Bottom-right current area / location banner
    kHudBitKeyGuide      = 1u << 5,  // Bottom-right key prompts, attack/action/1-More guides
    kHudBitEnemyBoss     = 1u << 6,  // Enemy/Boss HP bars, Down gauge, Hacking/Escape/Railgun gauges
    kHudBitDamageNumbers = 1u << 7,  // Floating damage numbers, hit/chance/danger/cover effects
    kHudBitLockOnReticle = 1u << 8,  // Lock-on marker, gun reticle, aim icon, bullet gauge
    kHudBitPhantomMove   = 1u << 9,  // Phantom Move & gimmick/suggested-skill world markers
    kHudBitAlertNavi     = 1u << 10, // Security Alert level, Navi/Futaba comms, item/status popups
    kHudBitDate          = 1u << 11, // Top-left Date / Time display
    kHudBitFinishers     = 1u << 13, // All-Out Attack & Showtime finisher overlays

    kHudMaskCoreBattle   = (1u << 12) - 1u, // Default core HUD (all except Finishers)
    kHudMaskAll          = ((1u << 12) - 1u) | (1u << 13)
};

struct CustomMemoryPatchSpec {
    bool enabled = false;
    std::string name;
    uintptr_t rva = 0;
    std::vector<uint8_t> expectedOriginal;
    std::vector<uint8_t> patchBytes;
};

struct Config {
    // [General]
    Language language = Language::Auto;
    UiTheme theme = UiTheme::Default;
    float uiScale = 1.0f;           // Main framework window scale (0.75 - 1.60)
    float hudScale = 1.0f;          // Top-left FPS monitor strip scale (0.75 - 1.80)
    bool enableLogging = true;
    int menuHotkey = 0x2D;          // VK_INSERT
    int toggleMiniHudHotkey = 0x24; // VK_HOME (toggles top-left FPS telemetry strip)
    bool showOverlayOnStartup = false;
    bool showMiniHud = true;
    bool hudShowBrand = true;
    bool hudShowFps = true;
    bool hudShowLow = true;
    bool hudShowFrametime = true;
    bool hudShowUpscaler = true;
    bool hudShowResolution = true;
    bool applyCpuAffinityFix = true;

    // [Framerate]
    bool fpsEnabled = true;
    int targetFps = 120;
    bool forceDisableVsync = true;
    bool allowTearing = true;
    bool useHighPrecisionLimiter = true;
    int toggleFpsHotkey = 0x77;   // VK_F8
    int cyclePresetHotkey = 0x78; // VK_F9
    bool autoDropCutsceneTo60 = true;

    // [Display] (Ultrawide & Custom Resolution)
    bool customResEnabled = false;
    int customResWidth = 0;       // 0 = Auto desktop width
    int customResHeight = 0;      // 0 = Auto desktop height
    bool ultrawideFixFov = true;  // Hor+ aspect ratio & FOV fix
    bool ultrawideFixUi = true;   // Keep 2D UI centered at 16:9 (no stretching)
    float additionalFovDeg = 0.0f;// Extra FOV offset in degrees (-10..+30)
    bool highResDynamicText = true; // 2x supersampled 4K dynamic UI text rendering

    // [BattleUI] (Granular HUD Toggle)
    bool hideBattleUi = false;
    uint32_t battleHudMask = kHudMaskCoreBattle;
    int toggleBattleUiHotkey = 0x7A; // VK_F11

    // [MemoryPatches]
    bool enableCustomPatches = false;
    std::vector<CustomMemoryPatchSpec> customPatches;

    // [Upscaler]
    UpscalerBackend upscalerBackend = UpscalerBackend::None;
    UpscalerQuality upscalerQuality = UpscalerQuality::NativeAA;
    DlssModelPreset dlssPreset = DlssModelPreset::Auto;
    float upscalerSharpness = 0.25f;
    bool enableDx12Interop = true;
    bool enableJitter = true;
    bool flipJitterSign = false;
    bool enableCameraMv = true;
    bool autoSyncRenderScale = true;
    bool fullResMenu3D = true;
    bool forceDisableAaAndMotionBlur = true;

    // [Mods] (Mod Loader & Prerequisite Settings)
    bool enableModLoader = true;
    bool dumpTextures = false;
    std::map<std::string, bool> modEnabledOverrides;
};

class ConfigManager {
public:
    static Config& Get();
    static std::filesystem::path GetConfigPath();
    static std::filesystem::path GetLogPath();
    static std::filesystem::path GetDataDir();
    static bool Load(const std::filesystem::path& moduleDir);
    static bool Save();
    static void ResetToDefaults();

    static const char* LanguageToString(Language lang);
    static const char* ThemeToString(UiTheme theme);
    static const char* BackendToString(UpscalerBackend backend);
    static const char* QualityToString(UpscalerQuality quality);
    static const char* DlssPresetToString(DlssModelPreset preset);
};

} // namespace p5s::core
