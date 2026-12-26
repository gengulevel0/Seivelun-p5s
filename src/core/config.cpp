#include "core/config.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace p5s::core {

namespace {

Config g_config;
std::filesystem::path g_configPath;
std::filesystem::path g_dataDir;

std::string Trim(std::string s) {
    auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool ParseBool(const std::string& v, bool fallback) {
    const std::string low = ToLower(Trim(v));
    if (low == "true" || low == "1" || low == "yes" || low == "on") return true;
    if (low == "false" || low == "0" || low == "no" || low == "off") return false;
    return fallback;
}

int ParseInt(const std::string& v, int fallback) {
    try {
        return std::stoi(Trim(v), nullptr, 0);
    } catch (...) {
        return fallback;
    }
}

float ParseFloat(const std::string& v, float fallback) {
    try {
        return std::stof(Trim(v));
    } catch (...) {
        return fallback;
    }
}

std::vector<uint8_t> ParseHexBytes(const std::string& hexStr) {
    std::vector<uint8_t> out;
    std::istringstream iss(hexStr);
    std::string tok;
    while (iss >> tok) {
        try {
            out.push_back(static_cast<uint8_t>(std::stoul(tok, nullptr, 16)));
        } catch (...) {
            out.clear();
            return out;
        }
    }
    return out;
}

bool ParseCustomPatch(const std::string& value, CustomMemoryPatchSpec& outSpec) {
    std::vector<std::string> parts;
    std::stringstream ss(value);
    std::string item;
    while (std::getline(ss, item, ',')) {
        parts.push_back(Trim(item));
    }
    if (parts.size() != 5) {
        return false;
    }
    outSpec.enabled = ParseBool(parts[0], false);
    outSpec.name = parts[1];
    try {
        outSpec.rva = static_cast<uintptr_t>(std::stoull(parts[2], nullptr, 16));
    } catch (...) {
        return false;
    }
    outSpec.expectedOriginal = ParseHexBytes(parts[3]);
    outSpec.patchBytes = ParseHexBytes(parts[4]);
    return !outSpec.expectedOriginal.empty() && !outSpec.patchBytes.empty() &&
           outSpec.expectedOriginal.size() == outSpec.patchBytes.size();
}

void SetHudBit(uint32_t& mask, BattleHudBit bit, bool enabled) {
    if (enabled) mask |= static_cast<uint32_t>(bit);
    else mask &= ~static_cast<uint32_t>(bit);
}

} // namespace

Config& ConfigManager::Get() {
    return g_config;
}

std::filesystem::path ConfigManager::GetConfigPath() {
    return g_configPath;
}

std::filesystem::path ConfigManager::GetLogPath() {
    return g_dataDir / "Seivelun.log";
}

std::filesystem::path ConfigManager::GetDataDir() {
    return g_dataDir;
}

void ConfigManager::ResetToDefaults() {
    g_config = Config{};
}

bool ConfigManager::Load(const std::filesystem::path& moduleDir) {
    const auto legacyIni = moduleDir / "Seivelun.ini";
    const auto subDir = moduleDir / "Seivelun";
    std::error_code ec;
    if (std::filesystem::exists(legacyIni, ec)) {
        g_dataDir = moduleDir;
        g_configPath = legacyIni;
    } else {
        std::filesystem::create_directories(subDir, ec);
        g_dataDir = std::filesystem::exists(subDir, ec) ? subDir : moduleDir;
        g_configPath = g_dataDir / "Seivelun.ini";
    }

    g_config = Config{};

    std::ifstream ifs(g_configPath);
    if (!ifs.is_open()) {
        Save();
        return false;
    }

    std::string section;
    std::string line;
    while (std::getline(ifs, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            section = ToLower(Trim(line.substr(1, line.size() - 2)));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = ToLower(Trim(line.substr(0, eq)));
        const std::string val = Trim(line.substr(eq + 1));

        if (section == "general") {
            if (key == "language") {
                const std::string low = ToLower(val);
                if (low == "zh" || low == "zh-cn" || low == "chinese") g_config.language = Language::ZhCN;
                else if (low == "en" || low == "en-us" || low == "english") g_config.language = Language::EnUS;
                else if (low == "ja" || low == "ja-jp" || low == "japanese" || low == "jp") g_config.language = Language::JaJP;
                else if (low == "ko" || low == "ko-kr" || low == "korean" || low == "kr") g_config.language = Language::KoKR;
                else if (low == "fr" || low == "fr-fr" || low == "french") g_config.language = Language::FrFR;
                else if (low == "it" || low == "it-it" || low == "italian") g_config.language = Language::ItIT;
                else if (low == "de" || low == "de-de" || low == "german") g_config.language = Language::DeDE;
                else if (low == "es" || low == "es-es" || low == "spanish") g_config.language = Language::EsES;
                else g_config.language = Language::Auto;
            } else if (key == "theme") {
                const std::string low = ToLower(val);
                if (low == "light" || low == "white") g_config.theme = UiTheme::Light;
                else if (low == "dark" || low == "black") g_config.theme = UiTheme::Dark;
                else if (low == "frenda") g_config.theme = UiTheme::Frenda;
                else g_config.theme = UiTheme::Default;
            }
            else if (key == "uiscale") g_config.uiScale = std::clamp(ParseFloat(val, g_config.uiScale), 0.75f, 1.60f);
            else if (key == "hudscale") g_config.hudScale = std::clamp(ParseFloat(val, g_config.hudScale), 0.75f, 1.80f);
            else if (key == "enablelogging") g_config.enableLogging = ParseBool(val, g_config.enableLogging);
            else if (key == "menuhotkey") g_config.menuHotkey = ParseInt(val, g_config.menuHotkey);
            else if (key == "toggleminihudhotkey") g_config.toggleMiniHudHotkey = ParseInt(val, g_config.toggleMiniHudHotkey);
            else if (key == "showoverlayonstartup") g_config.showOverlayOnStartup = ParseBool(val, g_config.showOverlayOnStartup);
            else if (key == "showminihud") g_config.showMiniHud = ParseBool(val, g_config.showMiniHud);
            else if (key == "hudshowbrand") g_config.hudShowBrand = ParseBool(val, g_config.hudShowBrand);
            else if (key == "hudshowfps") g_config.hudShowFps = ParseBool(val, g_config.hudShowFps);
            else if (key == "hudshowlow") g_config.hudShowLow = ParseBool(val, g_config.hudShowLow);
            else if (key == "hudshowframetime") g_config.hudShowFrametime = ParseBool(val, g_config.hudShowFrametime);
            else if (key == "hudshowupscaler") g_config.hudShowUpscaler = ParseBool(val, g_config.hudShowUpscaler);
            else if (key == "hudshowresolution") g_config.hudShowResolution = ParseBool(val, g_config.hudShowResolution);
            else if (key == "applycpuaffinityfix") g_config.applyCpuAffinityFix = ParseBool(val, g_config.applyCpuAffinityFix);
        } else if (section == "framerate") {
            if (key == "enabled") g_config.fpsEnabled = ParseBool(val, g_config.fpsEnabled);
            else if (key == "targetfps") g_config.targetFps = std::max(0, ParseInt(val, g_config.targetFps));
            else if (key == "forcedisablevsync") g_config.forceDisableVsync = ParseBool(val, g_config.forceDisableVsync);
            else if (key == "allowtearing") g_config.allowTearing = ParseBool(val, g_config.allowTearing);
            else if (key == "usehighprecisionlimiter") g_config.useHighPrecisionLimiter = ParseBool(val, g_config.useHighPrecisionLimiter);
            else if (key == "togglefpshotkey") g_config.toggleFpsHotkey = ParseInt(val, g_config.toggleFpsHotkey);
            else if (key == "cyclepresethotkey") g_config.cyclePresetHotkey = ParseInt(val, g_config.cyclePresetHotkey);
            else if (key == "autodropcutsceneto60") g_config.autoDropCutsceneTo60 = ParseBool(val, g_config.autoDropCutsceneTo60);
        } else if (section == "display") {
            if (key == "customresolution" || key == "customresenabled") g_config.customResEnabled = ParseBool(val, g_config.customResEnabled);
            else if (key == "customwidth" || key == "customreswidth") g_config.customResWidth = std::clamp(ParseInt(val, g_config.customResWidth), 0, 7680);
            else if (key == "customheight" || key == "customresheight") g_config.customResHeight = std::clamp(ParseInt(val, g_config.customResHeight), 0, 4320);
            else if (key == "ultrawidefixfov") g_config.ultrawideFixFov = ParseBool(val, g_config.ultrawideFixFov);
            else if (key == "ultrawidefixui") g_config.ultrawideFixUi = ParseBool(val, g_config.ultrawideFixUi);
            else if (key == "additionalfov" || key == "additionalfovdeg") g_config.additionalFovDeg = std::clamp(ParseFloat(val, g_config.additionalFovDeg), -15.0f, 35.0f);
            else if (key == "highresdynamictext") g_config.highResDynamicText = ParseBool(val, g_config.highResDynamicText);
        } else if (section == "battleui") {
            if (key == "hidebattleui") g_config.hideBattleUi = ParseBool(val, g_config.hideBattleUi);
            else if (key == "hideplayerhpsp")    SetHudBit(g_config.battleHudMask, kHudBitPlayerHpSp,    ParseBool(val, true));
            else if (key == "hidebatontouch")    SetHudBit(g_config.battleHudMask, kHudBitBatonTouch,    ParseBool(val, true));
            else if (key == "hideminimap")       SetHudBit(g_config.battleHudMask, kHudBitMinimap,       ParseBool(val, true));
            else if (key == "hidemission")       SetHudBit(g_config.battleHudMask, kHudBitMission,       ParseBool(val, true));
            else if (key == "hidelocation")      SetHudBit(g_config.battleHudMask, kHudBitLocation,      ParseBool(val, true));
            else if (key == "hidekeyguide")      SetHudBit(g_config.battleHudMask, kHudBitKeyGuide,      ParseBool(val, true));
            else if (key == "hideenemyboss")     SetHudBit(g_config.battleHudMask, kHudBitEnemyBoss,     ParseBool(val, true));
            else if (key == "hidedamagenumbers") SetHudBit(g_config.battleHudMask, kHudBitDamageNumbers, ParseBool(val, true));
            else if (key == "hidelockonreticle") SetHudBit(g_config.battleHudMask, kHudBitLockOnReticle, ParseBool(val, true));
            else if (key == "hidephantommove")   SetHudBit(g_config.battleHudMask, kHudBitPhantomMove,   ParseBool(val, true));
            else if (key == "hidealertnavi")     SetHudBit(g_config.battleHudMask, kHudBitAlertNavi,     ParseBool(val, true));
            else if (key == "hidedate")          SetHudBit(g_config.battleHudMask, kHudBitDate,          ParseBool(val, true));
            else if (key == "hidefinishers" || key == "hidebattlefinishers") SetHudBit(g_config.battleHudMask, kHudBitFinishers, ParseBool(val, false));
            else if (key == "togglebattleuihotkey") g_config.toggleBattleUiHotkey = ParseInt(val, g_config.toggleBattleUiHotkey);
        } else if (section == "memorypatches") {
            if (key == "enablecustompatches") {
                g_config.enableCustomPatches = ParseBool(val, g_config.enableCustomPatches);
            } else if (key.rfind("patch", 0) == 0) {
                CustomMemoryPatchSpec spec;
                if (ParseCustomPatch(val, spec)) {
                    g_config.customPatches.push_back(std::move(spec));
                }
            }
        } else if (section == "upscaler") {
            if (key == "backend") {
                const std::string low = ToLower(val);
                if (low == "dlss") g_config.upscalerBackend = UpscalerBackend::DLSS;
                else if (low == "fsr4") g_config.upscalerBackend = UpscalerBackend::FSR4;
                else if (low == "xess") g_config.upscalerBackend = UpscalerBackend::XeSS;
                else g_config.upscalerBackend = UpscalerBackend::None;
            } else if (key == "qualitypreset") {
                const std::string low = ToLower(val);
                if (low == "supersample20" || low == "2.0x" || low == "ssaa20") g_config.upscalerQuality = UpscalerQuality::SuperSample20;
                else if (low == "supersample15" || low == "1.5x" || low == "ssaa15") g_config.upscalerQuality = UpscalerQuality::SuperSample15;
                else if (low == "nativeaa" || low == "dlaa" || low == "1.0x") g_config.upscalerQuality = UpscalerQuality::NativeAA;
                else if (low == "ultraquality" || low == "0.8x") g_config.upscalerQuality = UpscalerQuality::UltraQuality;
                else if (low == "quality" || low == "0.7x") g_config.upscalerQuality = UpscalerQuality::Quality;
                else if (low == "balanced" || low == "0.6x") g_config.upscalerQuality = UpscalerQuality::Balanced;
                else if (low == "performance" || low == "ultraperformance" || low == "0.5x") g_config.upscalerQuality = UpscalerQuality::Performance;
            } else if (key == "dlsspreset") {
                const std::string low = ToLower(val);
                if (low == "fastcnn" || low == "cnn" || low == "e") g_config.dlssPreset = DlssModelPreset::FastCNN;
                else if (low == "transformerk" || low == "k") g_config.dlssPreset = DlssModelPreset::TransformerK;
                else if (low == "transformerm" || low == "m") g_config.dlssPreset = DlssModelPreset::TransformerM;
                else g_config.dlssPreset = DlssModelPreset::Auto;
            } else if (key == "sharpness") {
                g_config.upscalerSharpness = std::clamp(ParseFloat(val, g_config.upscalerSharpness), 0.0f, 1.0f);
            } else if (key == "enabledx12interop") {
                g_config.enableDx12Interop = ParseBool(val, g_config.enableDx12Interop);
            } else if (key == "enablejitter") {
                g_config.enableJitter = ParseBool(val, g_config.enableJitter);
            } else if (key == "flipjittersign") {
                g_config.flipJitterSign = ParseBool(val, g_config.flipJitterSign);
            } else if (key == "enablecameramv") {
                g_config.enableCameraMv = ParseBool(val, g_config.enableCameraMv);
            } else if (key == "autosyncrenderscale") {
                g_config.autoSyncRenderScale = ParseBool(val, g_config.autoSyncRenderScale);
            } else if (key == "fullresmenu3d") {
                g_config.fullResMenu3D = ParseBool(val, g_config.fullResMenu3D);
            } else if (key == "forcedisableaaandmotionblur") {
                g_config.forceDisableAaAndMotionBlur = ParseBool(val, g_config.forceDisableAaAndMotionBlur);
            }
        } else if (section == "mods") {
            if (key == "enablemodloader") {
                g_config.enableModLoader = ParseBool(val, g_config.enableModLoader);
            } else if (key == "dumptextures") {
                g_config.dumpTextures = ParseBool(val, g_config.dumpTextures);
            } else if (line.size() > 4 && (line.compare(0, 4, "Mod.") == 0 || line.compare(0, 4, "mod.") == 0)) {
                const std::string rawKey = Trim(line.substr(0, eq));
                if (rawKey.size() > 4) {
                    const std::string folderName = rawKey.substr(4);
                    g_config.modEnabledOverrides[folderName] = ParseBool(val, true);
                }
            }
        }
    }

    return true;
}

bool ConfigManager::Save() {
    if (g_configPath.empty()) {
        return false;
    }

    std::error_code ec;
    if (g_configPath.has_parent_path()) {
        std::filesystem::create_directories(g_configPath.parent_path(), ec);
    }

    std::ofstream ofs(g_configPath, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }

    auto bitOn = [](BattleHudBit b) { return (g_config.battleHudMask & static_cast<uint32_t>(b)) != 0u; };

    ofs << "; Seivelun Framework v" SEIVELUN_VERSION " (Seivelun-p5s)\n\n";
    ofs << "[General]\n";
    ofs << "Language=" << LanguageToString(g_config.language) << "\n";
    ofs << "Theme=" << ThemeToString(g_config.theme) << "\n";
    ofs << "UiScale=" << g_config.uiScale << "\n";
    ofs << "HudScale=" << g_config.hudScale << "\n";
    ofs << "EnableLogging=" << (g_config.enableLogging ? "true" : "false") << "\n";
    ofs << "MenuHotkey=0x" << std::hex << g_config.menuHotkey << std::dec << "\n";
    ofs << "ToggleMiniHudHotkey=0x" << std::hex << g_config.toggleMiniHudHotkey << std::dec << "\n";
    ofs << "ShowOverlayOnStartup=" << (g_config.showOverlayOnStartup ? "true" : "false") << "\n";
    ofs << "ShowMiniHud=" << (g_config.showMiniHud ? "true" : "false") << "\n";
    ofs << "HudShowBrand=" << (g_config.hudShowBrand ? "true" : "false") << "\n";
    ofs << "HudShowFps=" << (g_config.hudShowFps ? "true" : "false") << "\n";
    ofs << "HudShowLow=" << (g_config.hudShowLow ? "true" : "false") << "\n";
    ofs << "HudShowFrametime=" << (g_config.hudShowFrametime ? "true" : "false") << "\n";
    ofs << "HudShowUpscaler=" << (g_config.hudShowUpscaler ? "true" : "false") << "\n";
    ofs << "HudShowResolution=" << (g_config.hudShowResolution ? "true" : "false") << "\n";
    ofs << "ApplyCpuAffinityFix=" << (g_config.applyCpuAffinityFix ? "true" : "false") << "\n\n";

    ofs << "[Framerate]\n";
    ofs << "Enabled=" << (g_config.fpsEnabled ? "true" : "false") << "\n";
    ofs << "TargetFPS=" << g_config.targetFps << "\n";
    ofs << "ForceDisableVSync=" << (g_config.forceDisableVsync ? "true" : "false") << "\n";
    ofs << "AllowTearing=" << (g_config.allowTearing ? "true" : "false") << "\n";
    ofs << "UseHighPrecisionLimiter=" << (g_config.useHighPrecisionLimiter ? "true" : "false") << "\n";
    ofs << "ToggleFpsHotkey=0x" << std::hex << g_config.toggleFpsHotkey << std::dec << "\n";
    ofs << "CyclePresetHotkey=0x" << std::hex << g_config.cyclePresetHotkey << std::dec << "\n";
    ofs << "AutoDropCutsceneTo60=" << (g_config.autoDropCutsceneTo60 ? "true" : "false") << "\n\n";

    ofs << "[Display]\n";
    ofs << "CustomResolution=" << (g_config.customResEnabled ? "true" : "false") << "\n";
    ofs << "CustomWidth=" << g_config.customResWidth << "\n";
    ofs << "CustomHeight=" << g_config.customResHeight << "\n";
    ofs << "UltrawideFixFOV=" << (g_config.ultrawideFixFov ? "true" : "false") << "\n";
    ofs << "UltrawideFixUI=" << (g_config.ultrawideFixUi ? "true" : "false") << "\n";
    ofs << "AdditionalFOV=" << g_config.additionalFovDeg << "\n";
    ofs << "HighResDynamicText=" << (g_config.highResDynamicText ? "true" : "false") << "\n\n";

    ofs << "[BattleUI]\n";
    ofs << "HideBattleUI=" << (g_config.hideBattleUi ? "true" : "false") << "\n";
    ofs << "HidePlayerHpSp=" << (bitOn(kHudBitPlayerHpSp) ? "true" : "false") << "\n";
    ofs << "HideBatonTouch=" << (bitOn(kHudBitBatonTouch) ? "true" : "false") << "\n";
    ofs << "HideMinimap=" << (bitOn(kHudBitMinimap) ? "true" : "false") << "\n";
    ofs << "HideMission=" << (bitOn(kHudBitMission) ? "true" : "false") << "\n";
    ofs << "HideLocation=" << (bitOn(kHudBitLocation) ? "true" : "false") << "\n";
    ofs << "HideKeyGuide=" << (bitOn(kHudBitKeyGuide) ? "true" : "false") << "\n";
    ofs << "HideEnemyBoss=" << (bitOn(kHudBitEnemyBoss) ? "true" : "false") << "\n";
    ofs << "HideDamageNumbers=" << (bitOn(kHudBitDamageNumbers) ? "true" : "false") << "\n";
    ofs << "HideLockOnReticle=" << (bitOn(kHudBitLockOnReticle) ? "true" : "false") << "\n";
    ofs << "HidePhantomMove=" << (bitOn(kHudBitPhantomMove) ? "true" : "false") << "\n";
    ofs << "HideAlertNavi=" << (bitOn(kHudBitAlertNavi) ? "true" : "false") << "\n";
    ofs << "HideDate=" << (bitOn(kHudBitDate) ? "true" : "false") << "\n";
    ofs << "HideFinishers=" << (bitOn(kHudBitFinishers) ? "true" : "false") << "\n";
    ofs << "ToggleBattleUiHotkey=0x" << std::hex << g_config.toggleBattleUiHotkey << std::dec << "\n\n";

    ofs << "[MemoryPatches]\n";
    ofs << "EnableCustomPatches=" << (g_config.enableCustomPatches ? "true" : "false") << "\n\n";

    ofs << "[Upscaler]\n";
    ofs << "Backend=" << BackendToString(g_config.upscalerBackend) << "\n";
    ofs << "QualityPreset=" << QualityToString(g_config.upscalerQuality) << "\n";
    ofs << "DLSSPreset=" << DlssPresetToString(g_config.dlssPreset) << "\n";
    ofs << "Sharpness=" << g_config.upscalerSharpness << "\n";
    ofs << "EnableDX12Interop=" << (g_config.enableDx12Interop ? "true" : "false") << "\n";
    ofs << "EnableJitter=" << (g_config.enableJitter ? "true" : "false") << "\n";
    ofs << "FlipJitterSign=" << (g_config.flipJitterSign ? "true" : "false") << "\n";
    ofs << "EnableCameraMV=" << (g_config.enableCameraMv ? "true" : "false") << "\n";
    ofs << "AutoSyncRenderScale=" << (g_config.autoSyncRenderScale ? "true" : "false") << "\n";
    ofs << "FullResMenu3D=" << (g_config.fullResMenu3D ? "true" : "false") << "\n";
    ofs << "ForceDisableAAAndMotionBlur=" << (g_config.forceDisableAaAndMotionBlur ? "true" : "false") << "\n\n";

    ofs << "[Mods]\n";
    ofs << "EnableModLoader=" << (g_config.enableModLoader ? "true" : "false") << "\n";
    ofs << "DumpTextures=" << (g_config.dumpTextures ? "true" : "false") << "\n";
    for (const auto& kv : g_config.modEnabledOverrides) {
        ofs << "Mod." << kv.first << "=" << (kv.second ? "true" : "false") << "\n";
    }

    return true;
}

const char* ConfigManager::LanguageToString(Language lang) {
    switch (lang) {
        case Language::Auto: return "Auto";
        case Language::ZhCN: return "zh-CN";
        case Language::EnUS: return "en-US";
        case Language::JaJP: return "ja-JP";
        case Language::KoKR: return "ko-KR";
        case Language::FrFR: return "fr-FR";
        case Language::ItIT: return "it-IT";
        case Language::DeDE: return "de-DE";
        case Language::EsES: return "es-ES";
    }
    return "Auto";
}

const char* ConfigManager::ThemeToString(UiTheme theme) {
    switch (theme) {
        case UiTheme::Default: return "Default";
        case UiTheme::Light:   return "Light";
        case UiTheme::Dark:    return "Dark";
        case UiTheme::Frenda:  return "Frenda";
    }
    return "Default";
}

const char* ConfigManager::BackendToString(UpscalerBackend backend) {
    switch (backend) {
        case UpscalerBackend::None: return "None";
        case UpscalerBackend::DLSS: return "DLSS";
        case UpscalerBackend::FSR4: return "FSR4";
        case UpscalerBackend::XeSS: return "XeSS";
    }
    return "None";
}

const char* ConfigManager::QualityToString(UpscalerQuality quality) {
    switch (quality) {
        case UpscalerQuality::SuperSample20: return "SuperSample20";
        case UpscalerQuality::SuperSample15: return "SuperSample15";
        case UpscalerQuality::NativeAA:      return "NativeAA";
        case UpscalerQuality::UltraQuality:  return "UltraQuality";
        case UpscalerQuality::Quality:       return "Quality";
        case UpscalerQuality::Balanced:      return "Balanced";
        case UpscalerQuality::Performance:   return "Performance";
    }
    return "Quality";
}

const char* ConfigManager::DlssPresetToString(DlssModelPreset preset) {
    switch (preset) {
        case DlssModelPreset::Auto:         return "Auto";
        case DlssModelPreset::FastCNN:      return "FastCNN";
        case DlssModelPreset::TransformerK: return "TransformerK";
        case DlssModelPreset::TransformerM: return "TransformerM";
    }
    return "Auto";
}

} // namespace p5s::core
