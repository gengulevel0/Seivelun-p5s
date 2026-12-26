#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace p5s::mods {

struct ModEntry {
    std::string folderName;   // Unique key (directory name inside Seivelun\mods\)
    std::string displayName;  // From mod.json "name" (fallback: folderName)
    std::string version;      // From mod.json "version"
    std::string author;       // From mod.json "author"
    std::string description;  // From mod.json "description"
    int priority = 0;         // Higher priority wins on conflict
    bool enabled = true;
    std::filesystem::path rootDir;
    uint32_t textureFileCount = 0;
    uint32_t rdbFileCount = 0;
    std::string pluginFileName;         // From mod.json "plugin" or auto-detected *.dll
    std::filesystem::path pluginPath;   // Full path to plugin DLL if present
    std::string targetGame;             // From mod.json "game" (empty / "any" = universal; comma-separated supported)
    std::string minFrameworkVersion;    // From mod.json "minSeivelunVersion" (e.g. "1.3.0")
    bool compatible = true;             // False if game target or framework version does not match host
    std::string incompatReason;         // Human-readable reason when !compatible
};

struct ModSummaryStats {
    uint32_t totalMods = 0;
    uint32_t enabledMods = 0;
    uint32_t indexedTextures = 0;
    uint32_t indexedRdbFiles = 0;
    uint32_t loadedPlugins = 0;
};

class ModManager {
public:
    static ModManager& Get();

    void Initialize(const std::filesystem::path& dataDir);
    void RescanAndRebuild();

    std::filesystem::path GetModsDirectory() const;
    std::filesystem::path GetRdbCacheDirectory() const;

    // Snapshot for UI rendering
    std::vector<ModEntry> GetModsSnapshot() const;
    ModSummaryStats GetSummaryStats() const;

    // User toggles from Seivelun UI (updates Config and rebuilds active indices)
    void SetModEnabled(const std::string& folderName, bool enabled);
    void SetModPriority(const std::string& folderName, int priority);

    // Fast lock-shared runtime lookups (called from D3D11 and RDB hooks)
    bool HasTextureOverrides() const;
    bool HasRdbOverrides() const;
    uint64_t GetGeneration() const noexcept;
    std::optional<std::filesystem::path> FindTextureByHash(uint64_t mip0Hash) const;
    std::optional<std::filesystem::path> FindRdbLooseFile(uint32_t ktid) const;

private:
    ModManager() = default;

    void RebuildActiveMapsLocked();
    std::filesystem::path EnsureIdrkWrappedFile(uint32_t ktid, const std::filesystem::path& srcPath) const;

    mutable std::shared_mutex m_mutex;
    std::filesystem::path m_dataDir;
    std::filesystem::path m_modsDir;
    std::filesystem::path m_rdbCacheDir;

    std::vector<ModEntry> m_mods;
    std::unordered_map<uint64_t, std::filesystem::path> m_textureByHash;
    std::unordered_map<uint32_t, std::filesystem::path> m_rdbByKtid;
    std::atomic<bool> m_hasTextureOverrides{false};
    std::atomic<bool> m_hasRdbOverrides{false};
    std::atomic<uint64_t> m_generation{1};
    ModSummaryStats m_stats{};
};

} // namespace p5s::mods
