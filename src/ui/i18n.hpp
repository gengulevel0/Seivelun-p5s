#pragma once

#include "core/config.hpp"
#include <string>

namespace p5s::ui {

enum class StrId {
    // Window & Mini HUD
    WindowTitle,
    MiniHudMenuHint,
    MiniHudOff,

    // Branch Headers (collapsible module sections)
    BranchFps,
    BranchUpscaler,
    BranchDisplay,
    BranchBattleUi,
    BranchMods,
    BranchSettings,
    BranchHelp,

    // Footer & Common
    BtnSaveConfig,
    MsgSaved,
    BtnResetDefaults,
    MsgResetDone,
    BtnApply,
    BtnReset,
    ModeNative60,
    ModeHighFpsLock,

    // FPS Branch
    FpsTelemetryFmt,
    FrameTimeFmt,
    TargetFpsLabel,
    ExperimentalFpsLabel,
    ChkEnableHighFps,
    ChkFlatLinePacer,
    ChkForceDisableVsync,
    WarnExternalLimiter,
    BtnCpuAffinity,
    HotkeysFpsHint,
    NodeEngineStatus,
    EngineStatusFmt,
    EngineMetricsFmt,
    BtnScanModule,
    BtnReloadPatches,
    BtnRevertPatches,

    // Upscaler Branch
    GpuInfoFmt,
    PipelineInfoActiveFmt,
    PipelineInfoPlainFmt,
    LabelUpscalerBackend,
    BackendOff,
    BackendDlss,
    BackendFsr4,
    BackendXess,
    LabelDlssPreset,
    DlssPresetAuto,
    DlssPresetFastCnn,
    DlssPresetTransformerK,
    DlssPresetTransformerM,
    WarnDlssDrsOverride,
    LabelQualityScale,
    PresetSsaa20Dlaa,
    PresetSsaa20Native,
    PresetSsaa15Dlaa,
    PresetSsaa15Native,
    PresetNativeDlaa,
    PresetNativeAa,
    PresetUltraQuality,
    PresetQuality,
    PresetBalanced,
    PresetPerformance,
    PillPerf,
    PillBal,
    PillQual,
    PillUltra,
    PillDlaa,
    PillNativeAa,
    PillSs15,
    PillSs20,
    PillAutoRec,
    HintAutoRecFmt,
    SliderSharpness,
    ChkFullResMenu3D,
    ChkForceDisableAaMb,
    HintGameAaBlur,
    NodeUpscalerAdvanced,
    ChkHaltonJitter,
    ChkFlipJitterSign,
    ChkCameraMv,
    ChkSplitCompare,
    ChkResetEachFrame,
    SliderFineScaleFmt,
    BtnApplyFineScale,
    BtnCaptureFrame,

    // Display & Ultrawide Branch
    DisplayCurrentFmt,
    DisplayDesktopFmt,
    ChkEnableCustomRes,
    LabelResPresets,
    PresetAutoDesktop,
    LabelCustomWidth,
    LabelCustomHeight,
    BtnApplyCustomRes,
    MsgResAppliedLive,
    HintCustomResRestart,
    ChkUltrawideFixFov,
    SliderExtraFov,
    ChkUltrawideFixUi,
    HintUltrawideLive,
    StatusFovHookFmt,
    ChkHighResDynamicText,
    HintHighResDynamicText,
    StatusHighResTextActiveFmt,
    StatusHighResTextStandby,

    // Battle UI Branch (Master toggle + 14 granular elements)
    ChkHideBattleUi,
    BtnHudSelectCore,
    BtnHudClearAll,
    LabelHudElements,
    HudElPlayerHpSp,
    HudElBatonTouch,
    HudElMinimap,
    HudElMission,
    HudElLocation,
    HudElKeyGuide,
    HudElEnemyBoss,
    HudElDamageNumbers,
    HudElLockOnReticle,
    HudElPhantomMove,
    HudElAlertNavi,
    HudElDate,
    HudElFinishers,
    StatusBattleUiHiddenFmt,
    StatusBattleUiVisible,
    HintBattleUiSafe,
    StatusBattleUiHookUnavailable,

    // Settings Branch (Language, Theme, Scale, Mini HUD customization, Hotkeys)
    LabelLanguage,
    LangAuto,
    LangZhCN,
    LangEnUS,
    LangJaJP,
    LangKoKR,
    LangFrFR,
    LangItIT,
    LangDeDE,
    LangEsES,
    DetectedSystemLangFmt,
    LabelTheme,
    ThemeDefault,
    ThemeLight,
    ThemeDark,
    ThemeFrenda,
    SliderUiScale,
    SliderHudScale,
    ChkShowMiniHud,
    LabelHudItems,
    ChkHudShowBrand,
    ChkHudShowFps,
    ChkHudShowLow,
    ChkHudShowFrametime,
    ChkHudShowUpscaler,
    ChkHudShowResolution,
    ChkShowOverlayOnStartup,
    ChkEnableLogging,
    LabelHotkeyList,
    HotkeyInsertDesc,
    HotkeyHomeDesc,
    HotkeyF8Desc,
    HotkeyF9Desc,
    HotkeyF10Desc,
    HotkeyF11Desc,
    LabelConfigPathFmt,

    // Author Footer
    AuthorCredit,
    BtnBilibili,
    BtnYouTube,
    FeedbackEmailLabel,
    FeedbackNote,
    MsgEmailCopied,

    // Mods Branch (Mod Loader)
    ChkEnableModLoader,
    ModsSummaryFmt,
    ModsRuntimeStatsFmt,
    BtnRescanMods,
    BtnOpenModsDir,
    MsgModsRescanned,
    ModsEmptyHint,
    ModsRestartHint,
    ModMetaFmt,
    ModAssetsFmt,
    ChkDevDumpTextures,
    DevDumpStatusFmt,

    COUNT
};

// Detects the user's Windows UI language -> ZhCN / JaJP / EnUS
core::Language DetectSystemLanguage();

// Resolves core::Language::Auto to a concrete language (ZhCN / EnUS / JaJP)
core::Language GetActiveLanguage();

// Localized display name of a concrete language (for "Detected system language: ...")
const char* GetLanguageNativeName(core::Language lang);

// O(1) translation lookup for the currently active language
const char* Tr(StrId id);

// Collects every unique UTF-8 character across all 3 languages (ZH, EN, JA) for ImGui font atlas generation
void CollectAllGlyphText(std::string& out);

} // namespace p5s::ui
