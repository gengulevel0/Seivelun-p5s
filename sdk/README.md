# Seivelun Native Plugin SDK (C ABI v2)

`sdk/seivelun_plugin_api.h` defines the stable, single-header C ABI used by native C/C++ plugin DLLs hosted by **Seivelun Framework** (`v1.4.0+`, backwards-compatible with `v1.3.0` / ABI v1).

---

## Key Capabilities

- **Zero-Blocker ImGui Sharing**: Share Seivelun's live Dear ImGui (`v1.91.8`) context, allocator, themes, and dynamic CJK font atlas (`AddFontGlyphText`). Link only `imgui_core` (~500 KB DLL with a single OS import `KERNEL32.dll`).
- **Host SEH Crash Isolation & Circuit-Breaker**: Every plugin entry point (`Init`, `Shutdown`, `MenuSection`, `OverlayWindow`, `FrameObserver`, `LayoutObserver`, `WndProc`) is wrapped in a plain-C Windows SEH sandbox. If a plugin triggers an access violation or uncaught exception, Seivelun catches it, logs the fault code & address, unregisters all of that plugin's callbacks/services, marks the mod as `[Faulted: 0x... @ site]` in the Mod Loader UI, and keeps the game running.
- **Process Metadata & Pattern Scanning**: Inspect `api->gameId` (e.g. `"p5s"`), `gameExeName`, `gameBase`, `gameImageSize`, `gameTimeDateStamp`, and run IDA-style signature scans (`api->PatternScan`).
- **Graphics & Lifecycle Hooks**: Query `GetD3D11Device()`, `GetD3D11Context()`, `GetGameHwnd()`, install shared MinHook detours (`CreateAndEnableHook` / `DisableAndRemoveHook`), and register per-frame ticks (`RegisterFrameObserver`) or WndProc hotkeys (`RegisterWndProcObserver`).
- **Cross-Plugin Service Bus**: Plugins can publish and consume versioned C interfaces via `RegisterService` / `GetService` without coupling into Seivelun core. Registered services are automatically removed if their provider plugin unloads or faults.

---

## `mod.json` Manifest Schema

Place your plugin under `Seivelun\mods\<ModFolder>\`:

```json
{
  "name": "My Awesome Plugin",
  "version": "1.0.0",
  "author": "YourName",
  "game": "p5s",
  "minSeivelunVersion": "1.4.0",
  "description": "Short summary shown in Seivelun's Mod Loader.",
  "plugin": "MyPlugin.dll",
  "priority": 100,
  "enabled": true
}
```

- **`game`** *(optional)*: Target game ID (e.g. `"p5s"`), comma-separated list, or `"any"` / omitted for universal mods.
- **`minSeivelunVersion`** *(optional)*: Minimum host framework semver (e.g. `"1.3.0"` or `"1.4.0"`). Incompatible mods are automatically skipped and clearly marked in the UI.
- **`plugin`** *(optional)*: DLL filename inside the mod folder. If omitted, Seivelun auto-detects `plugin.dll` or the first `*.dll`.

---

## Minimal Plugin Example (C++20)

```cpp
#include "seivelun_plugin_api.h"
#include <imgui.h>
#include <string>

static const SeivelunHostApi* g_api = nullptr;
static std::string g_id = "MyPlugin";

static void BindImGui() {
    auto* ctx = static_cast<ImGuiContext*>(g_api->GetImGuiContext());
    if (!ctx) return;
    void *allocFn = nullptr, *freeFn = nullptr, *userData = nullptr;
    g_api->GetImGuiAllocators(&allocFn, &freeFn, &userData);
    ImGui::SetAllocatorFunctions(
        reinterpret_cast<ImGuiMemAllocFunc>(allocFn),
        reinterpret_cast<ImGuiMemFreeFunc>(freeFn),
        userData);
    ImGui::SetCurrentContext(ctx);
}

static void DrawSection(void*) {
    BindImGui();
    ImGui::Text("Host: Seivelun v%s | Game: %s",
                g_api->frameworkVersion,
                (g_api->structSize >= SEIVELUN_API_SIZE_V2 && g_api->gameId) ? g_api->gameId : "unknown");
}

static void OnFrame(float deltaSeconds, void*) {
    (void)deltaSeconds; // Called once per SwapChain::Present even when menu is hidden
}

extern "C" {

__declspec(dllexport) bool SeivelunPlugin_Init(const SeivelunHostApi* api, const SeivelunPluginContext* ctx) {
    // Forward-compatible ABI check (v2 is strictly append-only relative to v1)
    if (!api || api->apiVersion < SEIVELUN_PLUGIN_API_MIN_VERSION || api->structSize < SEIVELUN_API_SIZE_V1) {
        return false;
    }
    g_api = api;
    if (ctx && ctx->pluginId && ctx->pluginId[0]) g_id = ctx->pluginId;

    api->RegisterMenuSection(g_id.c_str(), "My Plugin Controls", &DrawSection, nullptr);

    // Check structSize before using ABI v2 fields
    if (api->apiVersion >= 2 && api->structSize >= SEIVELUN_API_SIZE_V2) {
        if (api->RegisterFrameObserver) {
            api->RegisterFrameObserver(g_id.c_str(), &OnFrame, nullptr);
        }
        // Scan main executable (pass 0, 0 to default to [gameBase, gameBase + gameImageSize))
        uintptr_t hit = 0;
        if (api->PatternScan && api->PatternScan(0, 0, "48 8B 05 ? ? ? ? E8", &hit, 1) > 0) {
            api->LogInfo("[MyPlugin] Pattern matched!");
        }
    }
    return true;
}

__declspec(dllexport) void SeivelunPlugin_Shutdown(void) {
    if (g_api && g_api->UnregisterAll) {
        g_api->UnregisterAll(g_id.c_str());
    }
    g_api = nullptr;
}

} // extern "C"
```

---

## Using the Cross-Plugin Service Bus (ABI v2)

```cpp
// Provider plugin:
static MyServiceV1 g_myService{ /* function pointers */ };
api->RegisterService(g_id.c_str(), "myplugin.service", &g_myService, 1);

// Consumer plugin:
uint32_t ver = 0;
auto* svc = static_cast<MyServiceV1*>(api->GetService("myplugin.service", &ver));
if (svc && ver >= 1) {
    // Call cross-plugin C API safely
}
```

---

## Reference / Test Plugin

See [`plugins/P5S-Persona-Editor/`](../plugins/P5S-Persona-Editor/) for a test plugin written to validate Seivelun's Mod Loader & Native Plugin SDK (demonstrating embedded UI rendering, dynamic Chinese glyph registration, layout event observation, and safe memory access).
