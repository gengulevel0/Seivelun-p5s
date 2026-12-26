#include "mods/mod_manager.hpp"
#include "mods/plugin_manager.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#ifndef SEIVELUN_GAME_ID
#define SEIVELUN_GAME_ID "p5s"
#endif

namespace p5s::mods {

namespace {

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool IsHexChar(char c) {
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

// Lightweight zero-dependency flat JSON field extractor for mod.json
bool ExtractJsonString(const std::string& json, const char* key, std::string& outVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;

    std::string res;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
                case 'n': res.push_back('\n'); break;
                case 'r': res.push_back('\r'); break;
                case 't': res.push_back('\t'); break;
                case '"': res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                default: res.push_back(esc); break;
            }
        } else if (c == '"') {
            outVal = res;
            return true;
        } else {
            res.push_back(c);
        }
    }
    return false;
}

bool ExtractJsonInt(const std::string& json, const char* key, int& outVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size()) return false;
    try {
        size_t consumed = 0;
        int v = std::stoi(json.substr(pos), &consumed, 10);
        if (consumed > 0) {
            outVal = v;
            return true;
        }
    } catch (...) {
    }
    return false;
}

bool ExtractJsonBool(const std::string& json, const char* key, bool& outVal) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (json.compare(pos, 4, "true") == 0) {
        outVal = true;
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        outVal = false;
        return true;
    }
    return false;
}

// Parses texture stem for a 16-hex-digit 64-bit hash:
//   - "a1b2c3d4e5f60718"
//   - "0xa1b2c3d4e5f60718"
//   - "<prefix>_a1b2c3d4e5f60718"  (e.g. "0x0035b95e_0_a1b2c3d4e5f60718")
bool ParseTextureHashFromStem(const std::string& stem, uint64_t& outHash) {
    std::string candidate = stem;
    const size_t underscore = stem.rfind('_');
    if (underscore != std::string::npos && underscore + 1 < stem.size()) {
        const std::string tail = stem.substr(underscore + 1);
        if (tail.size() == 16 || (tail.size() == 18 && (tail[0] == '0' && (tail[1] == 'x' || tail[1] == 'X')))) {
            candidate = tail;
        }
    }
    if (candidate.size() == 18 && candidate[0] == '0' && (candidate[1] == 'x' || candidate[1] == 'X')) {
        candidate = candidate.substr(2);
    }
    if (candidate.size() != 16) {
        return false;
    }
    for (char c : candidate) {
        if (!IsHexChar(c)) return false;
    }
    try {
        outHash = std::stoull(candidate, nullptr, 16);
        return outHash != 0;
    } catch (...) {
        return false;
    }
}

// Parses KTID from filenames like "0x34bc0363.file", "0x34BC0363.g1n", "34bc0363.file"
bool ParseKtidFromStem(const std::string& stem, uint32_t& outKtid) {
    std::string s = stem;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s = s.substr(2);
    }
    if (s.size() != 8) {
        return false;
    }
    for (char c : s) {
        if (!IsHexChar(c)) return false;
    }
    try {
        outKtid = static_cast<uint32_t>(std::stoul(s, nullptr, 16));
        return true;
    } catch (...) {
        return false;
    }
}

uint32_t GuessTypeKtidFromExtension(const std::string& extLower) {
    if (extLower == ".g1t") return 0xAFBEC60Cu;
    if (extLower == ".g1n") return 0x786DCD84u;
    if (extLower == ".g1m") return 0x563BDEF1u;
    if (extLower == ".g1a") return 0x17614AF5u;
    if (extLower == ".g1l") return 0x5599AA51u;
    return 0u;
}

std::string TrimAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

void ParseSemverTriplet(const std::string& v, int out[3]) {
    out[0] = 0; out[1] = 0; out[2] = 0;
    size_t i = 0;
    while (i < v.size() && (v[i] == 'v' || v[i] == 'V' || std::isspace(static_cast<unsigned char>(v[i])))) {
        ++i;
    }
    int part = 0;
    while (i < v.size() && part < 3) {
        if (std::isdigit(static_cast<unsigned char>(v[i]))) {
            int num = 0;
            while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
                num = num * 10 + (v[i] - '0');
                ++i;
            }
            out[part++] = num;
            if (i < v.size() && v[i] == '.') {
                ++i;
            } else {
                break;
            }
        } else {
            break;
        }
    }
}

int CompareSemver(const std::string& a, const std::string& b) {
    int va[3], vb[3];
    ParseSemverTriplet(a, va);
    ParseSemverTriplet(b, vb);
    for (int k = 0; k < 3; ++k) {
        if (va[k] < vb[k]) return -1;
        if (va[k] > vb[k]) return 1;
    }
    return 0;
}

bool MatchesTargetGameList(const std::string& targetGameSpec, const std::string& hostGameIdLower) {
    if (targetGameSpec.empty()) return true;
    size_t pos = 0;
    while (pos <= targetGameSpec.size()) {
        size_t sep = targetGameSpec.find(',', pos);
        const std::string tok = ToLowerAscii(TrimAscii(
            sep == std::string::npos ? targetGameSpec.substr(pos) : targetGameSpec.substr(pos, sep - pos)));
        if (tok == "any" || tok == "*" || tok == hostGameIdLower) {
            return true;
        }
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return false;
}

void ValidateModCompatibility(ModEntry& mod) {
    mod.compatible = true;
    mod.incompatReason.clear();

    const std::string hostGame = ToLowerAscii(SEIVELUN_GAME_ID);
    if (!mod.targetGame.empty() && !MatchesTargetGameList(mod.targetGame, hostGame)) {
        mod.compatible = false;
        mod.incompatReason = "game '" + mod.targetGame + "' != '" + hostGame + "'";
        return;
    }

    if (!mod.minFrameworkVersion.empty() && CompareSemver(SEIVELUN_VERSION, mod.minFrameworkVersion) < 0) {
        mod.compatible = false;
        mod.incompatReason = "requires Seivelun >= v" + mod.minFrameworkVersion + " (host v" + SEIVELUN_VERSION + ")";
        return;
    }
}

} // namespace

ModManager& ModManager::Get() {
    static ModManager instance;
    return instance;
}

void ModManager::Initialize(const std::filesystem::path& dataDir) {
    {
        std::unique_lock lock(m_mutex);
        m_dataDir = dataDir;
        m_modsDir = dataDir / "mods";
        m_rdbCacheDir = dataDir / ".rdb_cache";
        std::error_code ec;
        std::filesystem::create_directories(m_modsDir, ec);
    }
    RescanAndRebuild();
}

std::filesystem::path ModManager::GetModsDirectory() const {
    std::shared_lock lock(m_mutex);
    return m_modsDir;
}

std::filesystem::path ModManager::GetRdbCacheDirectory() const {
    std::shared_lock lock(m_mutex);
    return m_rdbCacheDir;
}

void ModManager::RescanAndRebuild() {
    std::vector<ModEntry> modsCopy;
    std::filesystem::path dataDirCopy;
    bool loaderEnabled = false;
    {
        std::unique_lock lock(m_mutex);
        m_mods.clear();
        m_textureByHash.clear();
        m_rdbByKtid.clear();
        m_stats = {};

        std::error_code ec;
        if (m_modsDir.empty() || !std::filesystem::exists(m_modsDir, ec)) {
            return;
        }

        const auto& cfg = core::ConfigManager::Get();
        loaderEnabled = cfg.enableModLoader;
        dataDirCopy = m_dataDir;

        for (const auto& entry : std::filesystem::directory_iterator(m_modsDir, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string folder = entry.path().filename().string();
            if (folder.empty() || folder[0] == '.') {
                continue;
            }

            ModEntry mod;
            mod.folderName = folder;
            mod.displayName = folder;
            mod.version = "1.0.0";
            mod.author = "Unknown";
            mod.rootDir = entry.path();
            mod.enabled = true;
            mod.priority = 0;

            // Parse optional mod.json
            const auto manifestPath = entry.path() / "mod.json";
            if (std::filesystem::exists(manifestPath, ec)) {
                std::ifstream ifs(manifestPath, std::ios::in | std::ios::binary);
                if (ifs.is_open()) {
                    std::ostringstream ss;
                    ss << ifs.rdbuf();
                    const std::string json = ss.str();
                    ExtractJsonString(json, "name", mod.displayName);
                    ExtractJsonString(json, "version", mod.version);
                    ExtractJsonString(json, "author", mod.author);
                    ExtractJsonString(json, "description", mod.description);
                    ExtractJsonString(json, "plugin", mod.pluginFileName);
                    ExtractJsonString(json, "game", mod.targetGame);
                    ExtractJsonString(json, "minSeivelunVersion", mod.minFrameworkVersion);
                    ExtractJsonInt(json, "priority", mod.priority);
                    ExtractJsonBool(json, "enabled", mod.enabled);
                }
            }

            ValidateModCompatibility(mod);
            if (!mod.compatible) {
                core::LogWarn("[ModManager] Skipping incompatible mod '%s': %s.",
                              mod.folderName.c_str(), mod.incompatReason.c_str());
            }

            // Resolve native plugin DLL (explicit "plugin" in mod.json, or fallback to plugin.dll / first *.dll in mod root)
            if (!mod.pluginFileName.empty()) {
                const auto candidate = entry.path() / mod.pluginFileName;
                if (std::filesystem::exists(candidate, ec) && std::filesystem::is_regular_file(candidate, ec)) {
                    mod.pluginPath = candidate;
                }
            } else {
                const auto defaultDll = entry.path() / "plugin.dll";
                if (std::filesystem::exists(defaultDll, ec) && std::filesystem::is_regular_file(defaultDll, ec)) {
                    mod.pluginFileName = "plugin.dll";
                    mod.pluginPath = defaultDll;
                } else {
                    for (const auto& f : std::filesystem::directory_iterator(entry.path(), ec)) {
                        if (!f.is_regular_file(ec)) continue;
                        if (ToLowerAscii(f.path().extension().string()) == ".dll") {
                            mod.pluginFileName = f.path().filename().string();
                            mod.pluginPath = f.path();
                            break;
                        }
                    }
                }
            }

            // Apply saved user enable/disable override from Seivelun.ini [Mods]
            auto itEn = cfg.modEnabledOverrides.find(folder);
            if (itEn != cfg.modEnabledOverrides.end()) {
                mod.enabled = itEn->second;
            }

            // Count textures and rdb files inside this mod
            const auto texDir = entry.path() / "textures";
            if (std::filesystem::exists(texDir, ec) && std::filesystem::is_directory(texDir, ec)) {
                for (const auto& f : std::filesystem::recursive_directory_iterator(texDir, ec)) {
                    if (!f.is_regular_file(ec)) continue;
                    const std::string ext = ToLowerAscii(f.path().extension().string());
                    if (ext == ".dds" || ext == ".png") {
                        uint64_t h = 0;
                        if (ParseTextureHashFromStem(f.path().stem().string(), h)) {
                            ++mod.textureFileCount;
                        }
                    }
                }
            }

            const auto rdbDir = entry.path() / "rdb";
            if (std::filesystem::exists(rdbDir, ec) && std::filesystem::is_directory(rdbDir, ec)) {
                for (const auto& f : std::filesystem::recursive_directory_iterator(rdbDir, ec)) {
                    if (!f.is_regular_file(ec)) continue;
                    uint32_t ktid = 0;
                    if (ParseKtidFromStem(f.path().stem().string(), ktid)) {
                        ++mod.rdbFileCount;
                    }
                }
            }

            m_mods.push_back(std::move(mod));
        }

        // Sort by priority ascending first (so higher priority overwrites lower when building maps),
        // then alphabetically for deterministic order.
        std::sort(m_mods.begin(), m_mods.end(), [](const ModEntry& a, const ModEntry& b) {
            if (a.priority != b.priority) return a.priority < b.priority;
            return a.folderName < b.folderName;
        });

        RebuildActiveMapsLocked();
        modsCopy = m_mods;
    }

    PluginManager::Get().SyncWithMods(modsCopy, dataDirCopy, loaderEnabled);

    {
        std::unique_lock lock(m_mutex);
        m_stats.loadedPlugins = PluginManager::Get().GetLoadedPluginCount();
        core::LogInfo(
            "[ModManager] Scanned '%s': %u mod(s) found (%u enabled) | %u texture override(s) | %u RDB loose override(s) | %u native plugin(s).",
            m_modsDir.string().c_str(),
            m_stats.totalMods,
            m_stats.enabledMods,
            m_stats.indexedTextures,
            m_stats.indexedRdbFiles,
            m_stats.loadedPlugins
        );
    }
}

void ModManager::RebuildActiveMapsLocked() {
    m_textureByHash.clear();
    m_rdbByKtid.clear();
    m_hasTextureOverrides.store(false, std::memory_order_relaxed);
    m_hasRdbOverrides.store(false, std::memory_order_relaxed);
    m_stats = {};
    m_stats.totalMods = static_cast<uint32_t>(m_mods.size());

    const auto& cfg = core::ConfigManager::Get();
    if (!cfg.enableModLoader) {
        return;
    }

    std::error_code ec;
    for (const auto& mod : m_mods) {
        if (!mod.enabled || !mod.compatible) continue;
        ++m_stats.enabledMods;

        const auto texDir = mod.rootDir / "textures";
        if (std::filesystem::exists(texDir, ec) && std::filesystem::is_directory(texDir, ec)) {
            for (const auto& f : std::filesystem::recursive_directory_iterator(texDir, ec)) {
                if (!f.is_regular_file(ec)) continue;
                const std::string ext = ToLowerAscii(f.path().extension().string());
                if (ext != ".dds" && ext != ".png") continue;

                uint64_t h = 0;
                if (ParseTextureHashFromStem(f.path().stem().string(), h)) {
                    // Prefer .dds over .png within same mod priority
                    auto it = m_textureByHash.find(h);
                    if (it == m_textureByHash.end() || ext == ".dds") {
                        m_textureByHash[h] = f.path();
                    }
                }
            }
        }

        const auto rdbDir = mod.rootDir / "rdb";
        if (std::filesystem::exists(rdbDir, ec) && std::filesystem::is_directory(rdbDir, ec)) {
            for (const auto& f : std::filesystem::recursive_directory_iterator(rdbDir, ec)) {
                if (!f.is_regular_file(ec)) continue;
                uint32_t ktid = 0;
                if (ParseKtidFromStem(f.path().stem().string(), ktid)) {
                    m_rdbByKtid[ktid] = EnsureIdrkWrappedFile(ktid, f.path());
                }
            }
        }
    }

    m_stats.indexedTextures = static_cast<uint32_t>(m_textureByHash.size());
    m_stats.indexedRdbFiles = static_cast<uint32_t>(m_rdbByKtid.size());
    m_hasTextureOverrides.store(!m_textureByHash.empty(), std::memory_order_release);
    m_hasRdbOverrides.store(!m_rdbByKtid.empty(), std::memory_order_release);
    m_generation.fetch_add(1, std::memory_order_release);
}

std::filesystem::path ModManager::EnsureIdrkWrappedFile(uint32_t ktid, const std::filesystem::path& srcPath) const {
    // Check if the file already begins with "IDRK0000"
    std::ifstream ifs(srcPath, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return srcPath;
    }
    char magic[8] = {};
    ifs.read(magic, 8);
    if (ifs.gcount() == 8 && std::memcmp(magic, "IDRK0000", 8) == 0) {
        return srcPath;
    }

    // Raw uncompressed asset (e.g. 0x34BC0363.g1n or .g1t): wrap in a 56-byte IDRK0000 header in .rdb_cache
    std::error_code ec;
    std::filesystem::create_directories(m_rdbCacheDir, ec);

    char nameBuf[32];
    std::snprintf(nameBuf, sizeof(nameBuf), "0x%08x.file", ktid);
    const auto cachedPath = m_rdbCacheDir / nameBuf;

    // Skip rebuild if cache is already newer than source
    if (std::filesystem::exists(cachedPath, ec)) {
        const auto srcTime = std::filesystem::last_write_time(srcPath, ec);
        const auto dstTime = std::filesystem::last_write_time(cachedPath, ec);
        if (!ec && dstTime >= srcTime) {
            return cachedPath;
        }
    }

    ifs.seekg(0, std::ios::end);
    const uint64_t payloadSize = static_cast<uint64_t>(ifs.tellg());
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> payload(static_cast<size_t>(payloadSize));
    if (payloadSize > 0) {
        ifs.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payloadSize));
    }

    // Standard uncompressed Koei Tecmo IDRK0000 header (56 bytes = 0x38)
    uint8_t hdr[56] = {};
    std::memcpy(hdr + 0x00, "IDRK0000", 8);
    const uint64_t entrySize = 56ULL + payloadSize;
    const uint32_t entryType = 0u;
    const uint32_t typeKtid = GuessTypeKtidFromExtension(ToLowerAscii(srcPath.extension().string()));
    const uint32_t flags = 0u; // Uncompressed, unencrypted
    std::memcpy(hdr + 0x08, &entrySize, 8);
    std::memcpy(hdr + 0x10, &payloadSize, 8);
    std::memcpy(hdr + 0x18, &payloadSize, 8);
    std::memcpy(hdr + 0x20, &entryType, 4);
    std::memcpy(hdr + 0x24, &ktid, 4);
    std::memcpy(hdr + 0x28, &typeKtid, 4);
    std::memcpy(hdr + 0x2C, &flags, 4);

    std::ofstream ofs(cachedPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return srcPath;
    }
    ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    if (!payload.empty()) {
        ofs.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    }
    ofs.close();

    core::LogInfo("[ModManager] Auto-wrapped raw RDB asset '%s' -> '%s' (KTID=0x%08X, %llu bytes).",
                  srcPath.filename().string().c_str(),
                  cachedPath.filename().string().c_str(),
                  ktid,
                  static_cast<unsigned long long>(payloadSize));
    return cachedPath;
}

std::vector<ModEntry> ModManager::GetModsSnapshot() const {
    std::shared_lock lock(m_mutex);
    // Present highest priority first in UI
    std::vector<ModEntry> out = m_mods;
    std::reverse(out.begin(), out.end());
    return out;
}

ModSummaryStats ModManager::GetSummaryStats() const {
    std::shared_lock lock(m_mutex);
    return m_stats;
}

void ModManager::SetModEnabled(const std::string& folderName, bool enabled) {
    std::vector<ModEntry> modsCopy;
    std::filesystem::path dataDirCopy;
    bool loaderEnabled = false;
    {
        std::unique_lock lock(m_mutex);
        auto& cfg = core::ConfigManager::Get();
        cfg.modEnabledOverrides[folderName] = enabled;
        for (auto& m : m_mods) {
            if (m.folderName == folderName) {
                m.enabled = enabled;
                break;
            }
        }
        RebuildActiveMapsLocked();
        modsCopy = m_mods;
        dataDirCopy = m_dataDir;
        loaderEnabled = cfg.enableModLoader;
    }
    PluginManager::Get().SyncWithMods(modsCopy, dataDirCopy, loaderEnabled);
    {
        std::unique_lock lock(m_mutex);
        m_stats.loadedPlugins = PluginManager::Get().GetLoadedPluginCount();
    }
    core::LogInfo("[ModManager] Mod '%s' %s.", folderName.c_str(), enabled ? "ENABLED" : "DISABLED");
}

void ModManager::SetModPriority(const std::string& folderName, int priority) {
    std::unique_lock lock(m_mutex);
    for (auto& m : m_mods) {
        if (m.folderName == folderName) {
            m.priority = priority;
            break;
        }
    }
    std::sort(m_mods.begin(), m_mods.end(), [](const ModEntry& a, const ModEntry& b) {
        if (a.priority != b.priority) return a.priority < b.priority;
        return a.folderName < b.folderName;
    });
    RebuildActiveMapsLocked();
}

bool ModManager::HasTextureOverrides() const {
    return m_hasTextureOverrides.load(std::memory_order_acquire);
}

bool ModManager::HasRdbOverrides() const {
    return m_hasRdbOverrides.load(std::memory_order_acquire);
}

uint64_t ModManager::GetGeneration() const noexcept {
    return m_generation.load(std::memory_order_acquire);
}

std::optional<std::filesystem::path> ModManager::FindTextureByHash(uint64_t mip0Hash) const {
    std::shared_lock lock(m_mutex);
    auto it = m_textureByHash.find(mip0Hash);
    if (it == m_textureByHash.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<std::filesystem::path> ModManager::FindRdbLooseFile(uint32_t ktid) const {
    std::shared_lock lock(m_mutex);
    auto it = m_rdbByKtid.find(ktid);
    if (it == m_rdbByKtid.end()) {
        return std::nullopt;
    }
    return it->second;
}

} // namespace p5s::mods
