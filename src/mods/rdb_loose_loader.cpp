#include "mods/rdb_loose_loader.hpp"
#include "mods/mod_manager.hpp"
#include "hooks/hook_manager.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"

#include <windows.h>
#include <cstring>
#include <cwctype>
#include <string>

namespace p5s::mods {

namespace {

// Verified P5S Steam v1.03 (TimeDateStamp = 0x6152B712) RVAs:
constexpr uintptr_t kRvaRdbOpenEntry      = 0x00D60070;
constexpr uintptr_t kRvaRdbGetKtidByIndex = 0x00D4B270;

using FnRdbGetKtidByIndex = uint32_t(__fastcall*)(void* rdbArchive, uint32_t entryIndex);
using FnRdbOpenEntry = void*(__fastcall*)(
    void* rdbArchive,
    void* loaderCtx,
    uint32_t entryIndex,
    uint32_t* pEntryFlags,
    void* a5,
    void* a6,
    void* a7,
    void* a8,
    void* a9,
    void* a10,
    void* a11
);
using FnCreateFileW = HANDLE(WINAPI*)(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile
);

FnRdbGetKtidByIndex g_fnGetKtidByIndex = nullptr;
FnRdbOpenEntry      g_origRdbOpenEntry = nullptr;
FnCreateFileW       g_origCreateFileW  = nullptr;

thread_local uint32_t g_tlsOverrideKtid = 0;
thread_local bool g_tlsHasOverride = false;
thread_local wchar_t g_tlsOverridePath[MAX_PATH * 2] = {};

std::atomic<uint64_t>* g_hitsCounter = nullptr;

// Extracts KTID from paths ending with "...0xXXXXXXXX.file"
bool TryParseKtidFromLooseFilePath(LPCWSTR path, uint32_t& outKtid) {
    if (!path) return false;
    const size_t len = std::wcslen(path);
    // Minimum "0x12345678.file" = 15 chars
    if (len < 15) return false;

    const wchar_t* tail = path + (len - 15);
    if (tail[0] != L'0' || (tail[1] != L'x' && tail[1] != L'X')) return false;
    if (tail[10] != L'.' ||
        std::towlower(tail[11]) != L'f' ||
        std::towlower(tail[12]) != L'i' ||
        std::towlower(tail[13]) != L'l' ||
        std::towlower(tail[14]) != L'e') {
        return false;
    }

    uint32_t val = 0;
    for (int i = 2; i < 10; ++i) {
        const wchar_t c = tail[i];
        uint32_t d = 0;
        if (c >= L'0' && c <= L'9') d = static_cast<uint32_t>(c - L'0');
        else if (c >= L'a' && c <= L'f') d = 10u + static_cast<uint32_t>(c - L'a');
        else if (c >= L'A' && c <= L'F') d = 10u + static_cast<uint32_t>(c - L'A');
        else return false;
        val = (val << 4) | d;
    }
    outKtid = val;
    return true;
}

void* __fastcall DetourRdbOpenEntry(
    void* rdbArchive,
    void* loaderCtx,
    uint32_t entryIndex,
    uint32_t* pEntryFlags,
    void* a5,
    void* a6,
    void* a7,
    void* a8,
    void* a9,
    void* a10,
    void* a11) {
    if (core::ConfigManager::Get().enableModLoader &&
        ModManager::Get().HasRdbOverrides() &&
        rdbArchive && pEntryFlags && g_fnGetKtidByIndex) {
        const uint32_t ktid = g_fnGetKtidByIndex(rdbArchive, entryIndex);
        if (ktid != 0xFFFFFFFFu) {
            if (auto loosePath = ModManager::Get().FindRdbLooseFile(ktid)) {
                const std::wstring wpath = loosePath->wstring();
                if (!wpath.empty() && wpath.size() < (std::size(g_tlsOverridePath) - 1)) {
                    // Force bit 28 (0x10000000 = loose file) on a local shadow copy of entry flags
                    // so the game's original RDB metadata in memory is never mutated!
                    uint32_t shadowFlags = (*pEntryFlags) | 0x10000000u;
                    g_tlsOverrideKtid = ktid;
                    std::wmemcpy(g_tlsOverridePath, wpath.c_str(), wpath.size() + 1);
                    g_tlsHasOverride = true;

                    void* res = g_origRdbOpenEntry(
                        rdbArchive, loaderCtx, entryIndex, &shadowFlags,
                        a5, a6, a7, a8, a9, a10, a11
                    );

                    g_tlsHasOverride = false;
                    g_tlsOverridePath[0] = L'\0';
                    if (res) {
                        return res;
                    }
                }
            }
        }
    }

    return g_origRdbOpenEntry(
        rdbArchive, loaderCtx, entryIndex, pEntryFlags,
        a5, a6, a7, a8, a9, a10, a11
    );
}

HANDLE WINAPI DetourCreateFileW(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile) {
    if (lpFileName && (dwDesiredAccess & GENERIC_READ) != 0 && dwCreationDisposition == OPEN_EXISTING) {
        if (g_tlsHasOverride && g_tlsOverridePath[0] != L'\0') {
            uint32_t ktid = 0;
            if (TryParseKtidFromLooseFilePath(lpFileName, ktid) && ktid == g_tlsOverrideKtid) {
                const uint64_t hits = g_hitsCounter ? (g_hitsCounter->fetch_add(1, std::memory_order_relaxed) + 1) : 0;
                if (hits <= 25 || (hits % 50) == 0) {
                    core::LogInfo("[RdbLooseLoader] Redirected KTID 0x%08X -> mod loose file (#%llu).",
                                  ktid, static_cast<unsigned long long>(hits));
                }
                return g_origCreateFileW(
                    g_tlsOverridePath, dwDesiredAccess, dwShareMode,
                    lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile
                );
            }
        } else if (core::ConfigManager::Get().enableModLoader && ModManager::Get().HasRdbOverrides()) {
            // Also catch natively-loose files in data\motor_rsc\data\0xXXXXXXXX.file
            uint32_t ktid = 0;
            if (TryParseKtidFromLooseFilePath(lpFileName, ktid)) {
                if (auto loosePath = ModManager::Get().FindRdbLooseFile(ktid)) {
                    if (g_hitsCounter) g_hitsCounter->fetch_add(1, std::memory_order_relaxed);
                    return g_origCreateFileW(
                        loosePath->wstring().c_str(), dwDesiredAccess, dwShareMode,
                        lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile
                    );
                }
            }
        }
    }

    return g_origCreateFileW(
        lpFileName, dwDesiredAccess, dwShareMode,
        lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile
    );
}

} // namespace

RdbLooseLoader& RdbLooseLoader::Get() {
    static RdbLooseLoader instance;
    return instance;
}

bool RdbLooseLoader::Initialize() {
    if (m_initialized) return true;
    g_hitsCounter = &m_redirectHits;

    // 1. Hook kernel32!CreateFileW
    if (HMODULE hK32 = GetModuleHandleW(L"kernel32.dll")) {
        void* fnCFW = reinterpret_cast<void*>(GetProcAddress(hK32, "CreateFileW"));
        if (fnCFW && hooks::HookManager::CreateAndEnable(
                fnCFW,
                reinterpret_cast<void*>(&DetourCreateFileW),
                reinterpret_cast<void**>(&g_origCreateFileW),
                "kernel32::CreateFileW")) {
            m_createFileWTarget = fnCFW;
        }
    }

    // 2. Verify game.exe prologue before hooking RDB loader (+0xD60070)
    const auto mainMod = core::memory::GetMainModuleInfo();
    if (mainMod && mainMod->base != 0) {
        const uintptr_t openAddr = mainMod->base + kRvaRdbOpenEntry;
        const uintptr_t ktidAddr = mainMod->base + kRvaRdbGetKtidByIndex;

        uint8_t openPrologue[8] = {};
        uint8_t ktidPrologue[6] = {};
        static constexpr uint8_t kExpectedOpen[8] = { 0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41 };
        static constexpr uint8_t kExpectedKtid[6] = { 0x48, 0x83, 0xEC, 0x18, 0x44, 0x8B };

        if (core::memory::SafeReadBytes(openAddr, openPrologue, sizeof(openPrologue)) &&
            core::memory::SafeReadBytes(ktidAddr, ktidPrologue, sizeof(ktidPrologue)) &&
            std::memcmp(openPrologue, kExpectedOpen, sizeof(kExpectedOpen)) == 0 &&
            std::memcmp(ktidPrologue, kExpectedKtid, sizeof(kExpectedKtid)) == 0) {
            g_fnGetKtidByIndex = reinterpret_cast<FnRdbGetKtidByIndex>(ktidAddr);
            if (hooks::HookManager::CreateAndEnable(
                    reinterpret_cast<void*>(openAddr),
                    reinterpret_cast<void*>(&DetourRdbOpenEntry),
                    reinterpret_cast<void**>(&g_origRdbOpenEntry),
                    "P5S::RdbOpenEntry")) {
                m_rdbOpenTarget = reinterpret_cast<void*>(openAddr);
            }
        } else {
            core::LogWarn("[RdbLooseLoader] RDB loader prologue mismatch — loose RDB override limited to existing loose files.");
        }
    }

    m_initialized = (m_createFileWTarget != nullptr);
    core::LogInfo("[RdbLooseLoader] Initialized (RdbOpenHook=%s, CreateFileW=%s).",
                  m_rdbOpenTarget ? "OK" : "No",
                  m_createFileWTarget ? "OK" : "No");
    return m_initialized;
}

void RdbLooseLoader::Shutdown() {
    if (m_rdbOpenTarget) {
        hooks::HookManager::DisableAndRemove(m_rdbOpenTarget, "P5S::RdbOpenEntry");
        m_rdbOpenTarget = nullptr;
    }
    if (m_createFileWTarget) {
        hooks::HookManager::DisableAndRemove(m_createFileWTarget, "kernel32::CreateFileW");
        m_createFileWTarget = nullptr;
    }
    m_initialized = false;
}

RdbLoaderStats RdbLooseLoader::GetStats() const {
    RdbLoaderStats s{};
    s.rdbHookActive = (m_rdbOpenTarget != nullptr);
    s.createFileHookActive = (m_createFileWTarget != nullptr);
    s.rdbRedirectHits = m_redirectHits.load(std::memory_order_relaxed);
    return s;
}

} // namespace p5s::mods
