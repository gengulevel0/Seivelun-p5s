#include "p5s_game_api.hpp"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace p5s_editor {

namespace {

using FnGetPersonaPtr = void* (__fastcall*)(int);
using FnGetTotalStat  = int16_t* (__fastcall*)(void*, int16_t*);
using FnGetBaseStat   = int16_t* (__fastcall*)(int16_t*, int, uint16_t);
using FnGetExpForLv   = int32_t* (__fastcall*)(int32_t*, int, uint16_t);
using FnGetStrById    = const char* (__fastcall*)(int);
using FnLayoutGetPers = void* (__fastcall*)(void*, int);
using FnLayoutRefresh = void (__fastcall*)(void*);
using FnLayoutGauges  = void (__fastcall*)(void*, int);

constexpr uintptr_t kMinValidPtr = 0x00010000ULL;

// ============================================================================
// Plain-C SEH-guarded helpers (NO C++ objects with destructors in __try scope!)
// ============================================================================

bool SehIsValidPersonaPtr(uintptr_t base, uintptr_t ptr) {
    if (base == 0 || ptr < kMinValidPtr) {
        return false;
    }
    __try {
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(ptr);
        if (vtbl != base + rva::kPersonaSaveVtbl) {
            return false;
        }
        const int16_t pid = *reinterpret_cast<const int16_t*>(ptr + rva::kOffPersonaId);
        return (pid >= 0 && pid <= rva::kMaxPersonaId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t SehCallGetPersonaPtr(uintptr_t base, uintptr_t fnRva, int personaId) {
    if (base == 0 || personaId < 0 || personaId > rva::kMaxPersonaId) {
        return 0;
    }
    __try {
        const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(base + rva::kSaveDataMgr);
        if (mgr < kMinValidPtr) {
            return 0;
        }
        auto fn = reinterpret_cast<FnGetPersonaPtr>(base + fnRva);
        void* p = fn(personaId);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        return SehIsValidPersonaPtr(base, addr) ? addr : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int SehGetCharaEquippedPersonaId(uintptr_t base, int charaId) {
    if (base == 0 || charaId < 0 || charaId > rva::kMaxCharaId) {
        return -1;
    }
    __try {
        const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(base + rva::kSaveDataMgr);
        if (mgr < kMinValidPtr) {
            return -1;
        }
        const uintptr_t charaSave = mgr + rva::kOffSaveSlot + rva::kOffCharaArray +
                                    static_cast<uintptr_t>(charaId) * rva::kOffCharaStride;
        const int16_t pid = *reinterpret_cast<const int16_t*>(charaSave + rva::kOffCharaPersonaId);
        return (pid >= 0 && pid <= rva::kMaxPersonaId) ? static_cast<int>(pid) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool SehReadSnapshot(uintptr_t base, uintptr_t ptr, PersonaSnapshot* out) {
    if (!out || !SehIsValidPersonaPtr(base, ptr)) {
        return false;
    }
    __try {
        out->ptr        = ptr;
        out->personaId  = *reinterpret_cast<const int16_t*>(ptr + rva::kOffPersonaId);
        out->level      = *reinterpret_cast<const uint16_t*>(ptr + rva::kOffLevel);
        out->accumPower = *reinterpret_cast<const uint16_t*>(ptr + rva::kOffAccumPower);
        out->exp        = *reinterpret_cast<const int32_t*>(ptr + rva::kOffExpCurrent);
        out->ownedFlag  = *reinterpret_cast<const uint8_t*>(ptr + rva::kOffOwnedFlag);

        for (int s = 0; s < rva::kSkillSlots; ++s) {
            out->skills[s] = *reinterpret_cast<const int16_t*>(ptr + rva::kOffSkills + static_cast<uintptr_t>(s) * 2u);
        }

        void* pVoid = reinterpret_cast<void*>(ptr);
        const int pid = static_cast<int>(out->personaId);
        const uint16_t lv = (out->level >= 1u && out->level <= 99u) ? out->level : 1u;

        for (int i = 0; i < 5; ++i) {
            const int16_t incense = *reinterpret_cast<const int16_t*>(ptr + rva::kOffIncenseByDisplayOrder[i]);
            int16_t baseVal = 0;
            int16_t partA = 0;
            int16_t partB = 0;
            int16_t totalVal = 0;

            auto fnBase  = reinterpret_cast<FnGetBaseStat>(base + rva::kFnGetBaseStat[i]);
            auto fnPartA = reinterpret_cast<FnGetTotalStat>(base + rva::kFnGetBonusPartA[i]);
            auto fnPartB = reinterpret_cast<FnGetTotalStat>(base + rva::kFnGetBonusPartB[i]);
            auto fnTotal = reinterpret_cast<FnGetTotalStat>(base + rva::kFnGetTotalStat[i]);

            fnBase(&baseVal, pid, lv);
            fnPartA(pVoid, &partA);
            fnPartB(pVoid, &partB);
            fnTotal(pVoid, &totalVal);

            out->baseStats[i]    = baseVal;
            out->incenseStats[i] = incense;
            out->fusionStats[i]  = static_cast<int16_t>((static_cast<int>(partA) + static_cast<int>(partB)) - static_cast<int>(incense));
            out->totalStats[i]   = totalVal;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehWriteIncense(uintptr_t base, uintptr_t ptr, int statIdx, int newIncense) {
    if (statIdx < 0 || statIdx >= 5 || !SehIsValidPersonaPtr(base, ptr)) {
        return false;
    }
    const int clamped = (newIncense < 0) ? 0 : (newIncense > 99 ? 99 : newIncense);
    __try {
        *reinterpret_cast<int16_t*>(ptr + rva::kOffIncenseByDisplayOrder[statIdx]) = static_cast<int16_t>(clamped);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehWriteLevel(uintptr_t base, uintptr_t ptr, int newLevel) {
    if (!SehIsValidPersonaPtr(base, ptr)) {
        return false;
    }
    const uint16_t lv = static_cast<uint16_t>(newLevel < 1 ? 1 : (newLevel > 99 ? 99 : newLevel));
    __try {
        const int pid = static_cast<int>(*reinterpret_cast<const int16_t*>(ptr + rva::kOffPersonaId));
        int32_t expVal = 0;
        auto fnExp = reinterpret_cast<FnGetExpForLv>(base + rva::kFnGetExpForLevel);
        fnExp(&expVal, pid, lv);
        if (expVal < 0) expVal = 0;

        *reinterpret_cast<uint16_t*>(ptr + rva::kOffLevel)      = lv;
        *reinterpret_cast<int32_t*>(ptr + rva::kOffExpCurrent)  = expVal;
        *reinterpret_cast<int32_t*>(ptr + rva::kOffExpPrev)     = expVal;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehWriteAccumPower(uintptr_t base, uintptr_t ptr, int newPower) {
    if (!SehIsValidPersonaPtr(base, ptr)) {
        return false;
    }
    const uint16_t clamped = static_cast<uint16_t>(newPower < 0 ? 0 : (newPower > 65534 ? 65534 : newPower));
    __try {
        *reinterpret_cast<uint16_t*>(ptr + rva::kOffAccumPower) = clamped;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehWriteSkill(uintptr_t base, uintptr_t ptr, int slotIdx, int skillId) {
    if (slotIdx < 0 || slotIdx >= rva::kSkillSlots || !SehIsValidPersonaPtr(base, ptr)) {
        return false;
    }
    if (skillId != -1 && (skillId < 0 || skillId > rva::kMaxSkillId)) {
        return false;
    }
    __try {
        *reinterpret_cast<int16_t*>(ptr + rva::kOffSkills + static_cast<uintptr_t>(slotIdx) * 2u) =
            static_cast<int16_t>(skillId);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

DetectKind ClassifyUiMode(int32_t mode, uint8_t compFlag) {
    if (mode == 5) {
        return DetectKind::VelvetFusion;
    }
    if (mode == 8 || (mode == 9 && compFlag != 0u)) {
        return DetectKind::VelvetCompendium;
    }
    return DetectKind::PersonaStatus;
}

bool SehResolveStatusParam(
    uintptr_t base,
    void* layoutSelf,
    uintptr_t* outPtr,
    int* outPersonaId,
    DetectKind* outKind) {
    if (base == 0 || !layoutSelf) {
        return false;
    }
    __try {
        const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(layoutSelf) - rva::kSubObjStatusParameter;
        const int32_t mode = *reinterpret_cast<const int32_t*>(selfAddr + 0x30u);
        const int32_t pid  = *reinterpret_cast<const int32_t*>(selfAddr + 0x38u);
        const uint8_t comp = *reinterpret_cast<const uint8_t*>(selfAddr + 0x3Cu);
        if (pid < 0 || pid > rva::kMaxPersonaId) {
            return false;
        }
        auto fnGet = reinterpret_cast<FnLayoutGetPers>(base + rva::kFnStatusParamGetPersona);
        void* p = fnGet(reinterpret_cast<void*>(selfAddr), pid);
        const uintptr_t pAddr = reinterpret_cast<uintptr_t>(p);
        if (!SehIsValidPersonaPtr(base, pAddr)) {
            return false;
        }
        *outPtr = pAddr;
        *outPersonaId = pid;
        *outKind = ClassifyUiMode(mode, comp);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehResolveStatusSkill(
    uintptr_t base,
    void* layoutSelf,
    uintptr_t* outPtr,
    int* outPersonaId,
    DetectKind* outKind) {
    if (base == 0 || !layoutSelf) {
        return false;
    }
    __try {
        const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(layoutSelf) - rva::kSubObjStatusSkill;
        const int32_t pid  = *reinterpret_cast<const int32_t*>(selfAddr + 0x3088u);
        const int32_t mode = *reinterpret_cast<const int32_t*>(selfAddr + 0x3090u);
        const uint8_t comp = *reinterpret_cast<const uint8_t*>(selfAddr + 0x3140u);
        if (pid < 0 || pid > rva::kMaxPersonaId) {
            return false;
        }
        auto fnGet = reinterpret_cast<FnLayoutGetPers>(base + rva::kFnStatusSkillGetPersona);
        void* p = fnGet(reinterpret_cast<void*>(selfAddr), pid);
        const uintptr_t pAddr = reinterpret_cast<uintptr_t>(p);
        if (!SehIsValidPersonaPtr(base, pAddr)) {
            return false;
        }
        *outPtr = pAddr;
        *outPersonaId = pid;
        *outKind = ClassifyUiMode(mode, comp);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehResolveStatusDetail(
    uintptr_t base,
    void* layoutSelf,
    uintptr_t* outPtr,
    int* outPersonaId,
    int* outCharaId) {
    if (base == 0 || !layoutSelf) {
        return false;
    }
    __try {
        const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(layoutSelf) - rva::kSubObjStatusDetail;
        const int32_t charaId = *reinterpret_cast<const int32_t*>(selfAddr + 0x30u);
        if (charaId < 0 || charaId > rva::kMaxCharaId) {
            return false;
        }
        const int pid = SehGetCharaEquippedPersonaId(base, charaId);
        if (pid < 0) {
            return false;
        }
        const uintptr_t pAddr = SehCallGetPersonaPtr(base, rva::kFnGetActivePersona, pid);
        if (pAddr == 0) {
            return false;
        }
        *outPtr = pAddr;
        *outPersonaId = pid;
        *outCharaId = charaId;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SehRefreshStatusParam(uintptr_t base, void* layoutSelf) {
    if (base == 0 || !layoutSelf) return;
    __try {
        void* selfObj = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(layoutSelf) - rva::kSubObjStatusParameter);
        auto fnRefresh = reinterpret_cast<FnLayoutRefresh>(base + rva::kFnStatusParamRefresh);
        auto fnGauges  = reinterpret_cast<FnLayoutGauges>(base + rva::kFnStatusParamGauges);
        fnRefresh(selfObj);
        fnGauges(selfObj, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void SehRefreshStatusSkill(uintptr_t base, void* layoutSelf) {
    if (base == 0 || !layoutSelf) return;
    __try {
        void* selfObj = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(layoutSelf) - rva::kSubObjStatusSkill);
        auto fnReload = reinterpret_cast<FnLayoutRefresh>(base + rva::kFnStatusSkillReload);
        fnReload(selfObj);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool SehAreStringTablesReady(uintptr_t base) {
    if (base == 0) return false;
    __try {
        const uintptr_t skillFix = *reinterpret_cast<const uintptr_t*>(base + rva::kAllSkillFixData);
        const uintptr_t pBuf     = *reinterpret_cast<const uintptr_t*>(base + rva::kPersonaStrBuffer);
        const uintptr_t sBuf     = *reinterpret_cast<const uintptr_t*>(base + rva::kSkillStrBuffer);
        return (skillFix >= kMinValidPtr && pBuf >= kMinValidPtr && sBuf >= kMinValidPtr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehGetSkillMeta(uintptr_t base, int skillId, int16_t* outElemIcon, int8_t* outKind) {
    if (base == 0 || skillId < 0 || skillId > rva::kMaxSkillId) {
        return false;
    }
    __try {
        const uintptr_t fix = *reinterpret_cast<const uintptr_t*>(base + rva::kAllSkillFixData);
        if (fix < kMinValidPtr) return false;
        const int32_t idx = *reinterpret_cast<const int32_t*>(fix + 0x2BC8u + static_cast<uintptr_t>(skillId) * 4u);
        const int32_t count = *reinterpret_cast<const int32_t*>(fix + 0x36D0u);
        if (idx < 0 || idx >= count) return false;
        const uintptr_t payload = *reinterpret_cast<const uintptr_t*>(fix + static_cast<uintptr_t>(idx) * 16u + 0x10u);
        if (payload < kMinValidPtr) return false;
        if (outElemIcon) *outElemIcon = *reinterpret_cast<const int16_t*>(payload + 0x0Eu);
        if (outKind)     *outKind     = *reinterpret_cast<const int8_t*>(payload + 0x1Cu);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SehCollectLearnableSkills(uintptr_t base, bool outLearnable[rva::kMaxSkillId + 1]) {
    std::memset(outLearnable, 0, sizeof(bool) * (rva::kMaxSkillId + 1));
    if (base == 0) return;
    __try {
        const uintptr_t tbl = *reinterpret_cast<const uintptr_t*>(base + rva::kPersonaLearnTable);
        if (tbl < kMinValidPtr) return;
        for (int row = 0; row < 30; ++row) {
            const int32_t idx = *reinterpret_cast<const int32_t*>(tbl + 0x23ACu + static_cast<uintptr_t>(row) * 4u);
            if (idx < 0 || idx > 29) continue;
            const uintptr_t rowPtr = tbl + 0x0Cu + static_cast<uintptr_t>(idx) * 0x130u;
            for (int pid = 0; pid <= rva::kMaxPersonaId; ++pid) {
                const int16_t sid = *reinterpret_cast<const int16_t*>(rowPtr + static_cast<uintptr_t>(pid) * 2u);
                if (sid >= 0 && sid <= rva::kMaxSkillId) {
                    outLearnable[sid] = true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

SkillCategory ClassifySkill(int16_t elemIcon, int8_t skillKind, bool isObtainable, bool hasDesc) {
    if (!isObtainable || skillKind == 2 || !hasDesc || elemIcon < 0 || elemIcon > 14) {
        return SkillCategory::Special;
    }
    if (skillKind == 1 || elemIcon == 14) {
        return SkillCategory::Passive;
    }
    if (elemIcon == 0 || elemIcon == 1) {
        return SkillCategory::Physical;
    }
    if (elemIcon >= 2 && elemIcon <= 10) {
        return SkillCategory::Magic;
    }
    return SkillCategory::Support;
}

bool SehCopyGameString(uintptr_t base, uintptr_t fnRva, int id, char* outBuf, size_t outCap) {
    if (base == 0 || !outBuf || outCap < 2) return false;
    outBuf[0] = '\0';
    __try {
        auto fn = reinterpret_cast<FnGetStrById>(base + fnRva);
        const char* s = fn(id);
        if (reinterpret_cast<uintptr_t>(s) < kMinValidPtr) {
            return false;
        }
        size_t n = 0;
        while (n + 1 < outCap && s[n] != '\0') {
            outBuf[n] = s[n];
            ++n;
        }
        outBuf[n] = '\0';
        return n > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
        return false;
    }
}

// Sanitize P5S inline control markers (newlines, tabs, control bytes) for crisp ImGui display
std::string CleanGameText(const char* raw) {
    std::string out;
    if (!raw) return out;
    out.reserve(64);
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(raw); *p; ++p) {
        const unsigned char c = *p;
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else if (c >= 0x20u) {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& ch : out) {
        if (static_cast<unsigned char>(ch) < 0x80u) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
    }
    return out;
}

} // namespace

bool IsValidPersonaPtr(uintptr_t gameBase, uintptr_t ptr) {
    return SehIsValidPersonaPtr(gameBase, ptr);
}

uintptr_t GetActivePersonaPtr(uintptr_t gameBase, int personaId) {
    return SehCallGetPersonaPtr(gameBase, rva::kFnGetActivePersona, personaId);
}

uintptr_t GetCompendiumPersonaPtr(uintptr_t gameBase, int personaId) {
    return SehCallGetPersonaPtr(gameBase, rva::kFnGetCompendiumPersona, personaId);
}

int GetCharaEquippedPersonaId(uintptr_t gameBase, int charaId) {
    return SehGetCharaEquippedPersonaId(gameBase, charaId);
}

bool ReadPersonaSnapshot(uintptr_t gameBase, uintptr_t personaPtr, PersonaSnapshot& out) {
    return SehReadSnapshot(gameBase, personaPtr, &out);
}

bool WritePersonaStatTotal(uintptr_t gameBase, uintptr_t personaPtr, int statIdx, int targetTotal) {
    if (statIdx < 0 || statIdx >= 5) return false;
    PersonaSnapshot snap{};
    if (!SehReadSnapshot(gameBase, personaPtr, &snap)) {
        return false;
    }
    const int clampedTarget = std::clamp(targetTotal, 1, 99);
    const int basePlusFusion = static_cast<int>(snap.baseStats[statIdx]) + static_cast<int>(snap.fusionStats[statIdx]);
    const int desiredIncense = std::clamp(clampedTarget - basePlusFusion, 0, 99);
    return SehWriteIncense(gameBase, personaPtr, statIdx, desiredIncense);
}

bool WritePersonaIncense(uintptr_t gameBase, uintptr_t personaPtr, int statIdx, int newIncense) {
    return SehWriteIncense(gameBase, personaPtr, statIdx, newIncense);
}

bool WritePersonaLevel(uintptr_t gameBase, uintptr_t personaPtr, int newLevel) {
    return SehWriteLevel(gameBase, personaPtr, newLevel);
}

bool WritePersonaAccumPower(uintptr_t gameBase, uintptr_t personaPtr, int newPower) {
    return SehWriteAccumPower(gameBase, personaPtr, newPower);
}

bool WritePersonaSkill(uintptr_t gameBase, uintptr_t personaPtr, int slotIdx, int skillId) {
    return SehWriteSkill(gameBase, personaPtr, slotIdx, skillId);
}

bool ResolveFromStatusParam(uintptr_t gameBase, void* layoutSelf, uintptr_t& outPtr, int& outPersonaId, DetectKind& outKind) {
    return SehResolveStatusParam(gameBase, layoutSelf, &outPtr, &outPersonaId, &outKind);
}

bool ResolveFromStatusSkill(uintptr_t gameBase, void* layoutSelf, uintptr_t& outPtr, int& outPersonaId, DetectKind& outKind) {
    return SehResolveStatusSkill(gameBase, layoutSelf, &outPtr, &outPersonaId, &outKind);
}

bool ResolveFromStatusDetail(uintptr_t gameBase, void* layoutSelf, uintptr_t& outPtr, int& outPersonaId, int& outCharaId) {
    return SehResolveStatusDetail(gameBase, layoutSelf, &outPtr, &outPersonaId, &outCharaId);
}

void RefreshStatusParamUi(uintptr_t gameBase, void* layoutSelf) {
    SehRefreshStatusParam(gameBase, layoutSelf);
}

void RefreshStatusSkillUi(uintptr_t gameBase, void* layoutSelf) {
    SehRefreshStatusSkill(gameBase, layoutSelf);
}

bool TryLoadGameStrings(uintptr_t gameBase, GameStringCache& cache) {
    if (cache.loaded) {
        return true;
    }
    if (!SehAreStringTablesReady(gameBase)) {
        return false;
    }

    char buf[512]{};
    std::string glyphs;
    glyphs.reserve(32768);

    // 1. Persona names (0..100)
    int validPersonas = 0;
    for (int id = 0; id <= rva::kMaxPersonaId; ++id) {
        if (SehCopyGameString(gameBase, rva::kFnGetPersonaName, id, buf, sizeof(buf))) {
            cache.personaNames[id] = CleanGameText(buf);
            if (!cache.personaNames[id].empty()) {
                glyphs.append(cache.personaNames[id]);
                ++validPersonas;
            }
        }
    }
    if (validPersonas == 0) {
        return false; // String table not populated yet
    }

    // 2. Playable character names (0..9)
    for (int id = 0; id <= rva::kMaxCharaId; ++id) {
        if (SehCopyGameString(gameBase, rva::kFnGetCharaName, id, buf, sizeof(buf))) {
            cache.charaNames[id] = CleanGameText(buf);
            glyphs.append(cache.charaNames[id]);
        }
    }

    // 3. Valid Skills (0..699) + descriptions + category metadata (preserving original ID order)
    bool learnable[rva::kMaxSkillId + 1]{};
    SehCollectLearnableSkills(gameBase, learnable);

    cache.skills.clear();
    cache.skills.reserve(450);
    for (int id = 0; id <= rva::kMaxSkillId; ++id) {
        int16_t elemIcon = -1;
        int8_t skillKind = 0;
        if (!SehGetSkillMeta(gameBase, id, &elemIcon, &skillKind)) {
            continue;
        }
        if (!SehCopyGameString(gameBase, rva::kFnGetSkillName, id, buf, sizeof(buf))) {
            continue;
        }
        std::string name = CleanGameText(buf);
        if (name.empty() || name == "-" || name == "dummy" || name == "DUMMY") {
            continue;
        }
        std::string desc;
        if (SehCopyGameString(gameBase, rva::kFnGetSkillDesc, id, buf, sizeof(buf))) {
            desc = CleanGameText(buf);
        }
        const bool hasDesc = (!desc.empty() && desc != "-" && desc != "－");

        char idTag[24];
        std::snprintf(idTag, sizeof(idTag), "%d %03x ", id, id);

        SkillInfo info{};
        info.id = id;
        info.elemIcon = elemIcon;
        info.skillKind = skillKind;
        info.isObtainable = learnable[id] && hasDesc && (skillKind != 2) && (elemIcon >= 0 && elemIcon <= 14);
        info.category = ClassifySkill(elemIcon, skillKind, learnable[id], hasDesc);
        info.name = std::move(name);
        info.desc = std::move(desc);
        info.searchLower = ToLowerAscii(std::string(idTag) + info.name + " " + info.desc);

        glyphs.append(info.name);
        glyphs.append(info.desc);
        cache.skills.push_back(std::move(info));
    }

    cache.allGlyphText = std::move(glyphs);
    cache.loaded = !cache.skills.empty();
    return cache.loaded;
}

} // namespace p5s_editor
