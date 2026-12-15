#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace p5s_editor {

// ============================================================================
// Verified P5S Steam v1.03 (TimeDateStamp = 0x6152B712) RVAs & Struct Offsets
// ============================================================================
namespace rva {

// Global singleton pointers (dereference *(uintptr_t*)(gameBase + RVA))
inline constexpr uintptr_t kSaveDataMgr       = 0x02357FE0u;
inline constexpr uintptr_t kAllSkillFixData   = 0x02380908u;
inline constexpr uintptr_t kPersonaLearnTable = 0x02417778u;
inline constexpr uintptr_t kPersonaStrBuffer  = 0x0241C668u;
inline constexpr uintptr_t kSkillStrBuffer    = 0x0241C678u;
inline constexpr uintptr_t kLayoutMgr         = 0x024A84F0u;

// Verified CPersonaSaveData vtable RVA (used to validate live pointers)
inline constexpr uintptr_t kPersonaSaveVtbl   = 0x019656B0u;

// Save slot & array offsets inside CSaveDataManager
inline constexpr uintptr_t kOffSaveSlot       = 0x55DEA8u;
inline constexpr uintptr_t kOffCharaArray     = 0x7F968u;  // stride 0x88, equipped personaId int16 at +0x20
inline constexpr uintptr_t kOffCharaStride    = 0x88u;
inline constexpr uintptr_t kOffCharaPersonaId = 0x20u;

// CPersonaSaveData (size 0x48 = 72 bytes) verified member offsets
inline constexpr uintptr_t kOffAccumPower     = 0x12u; // uint16_t (0..65534)
inline constexpr uintptr_t kOffIncenseSt      = 0x18u; // int16_t  (0..99)
inline constexpr uintptr_t kOffIncenseEn      = 0x1Au; // int16_t  (0..99) - NOTE: En is at +0x1A, Ma at +0x1C!
inline constexpr uintptr_t kOffIncenseMa      = 0x1Cu; // int16_t  (0..99)
inline constexpr uintptr_t kOffIncenseAg      = 0x1Eu; // int16_t  (0..99)
inline constexpr uintptr_t kOffIncenseLu      = 0x20u; // int16_t  (0..99)
inline constexpr uintptr_t kOffExpCurrent     = 0x28u; // int32_t
inline constexpr uintptr_t kOffExpPrev        = 0x2Cu; // int32_t
inline constexpr uintptr_t kOffLevel          = 0x30u; // uint16_t (1..99)
inline constexpr uintptr_t kOffSkills         = 0x32u; // int16_t[8] (-1 = empty, 0..699 = skill ID)
inline constexpr uintptr_t kOffPersonaId      = 0x42u; // int16_t  (0..100)
inline constexpr uintptr_t kOffOwnedFlag      = 0x45u; // uint8_t  (non-zero when owned/active)

// Native game functions
inline constexpr uintptr_t kFnGetActivePersona     = 0x00397FF0u; // void* (int personaId)
inline constexpr uintptr_t kFnGetCompendiumPersona = 0x004BB420u; // void* (int personaId)
inline constexpr uintptr_t kFnGetExpForLevel       = 0x00324FE0u; // int32_t* (int32_t* out, int personaId, uint16_t level)

// Total stat getters (St, Ma, En, Ag, Lu) - int16_t* (void* persona, int16_t* out)
inline constexpr uintptr_t kFnGetTotalStat[5] = {
    0x00398730u, // St
    0x00397A70u, // Ma
    0x00398900u, // En
    0x00394C30u, // Ag
    0x00397D00u  // Lu
};

// Base stat at level getters (St, Ma, En, Ag, Lu) - int16_t* (int16_t* out, int personaId, uint16_t level)
inline constexpr uintptr_t kFnGetBaseStat[5] = {
    0x003251B0u, // St
    0x00325230u, // Ma
    0x003252B0u, // En
    0x00325330u, // Ag
    0x003253B0u  // Lu
};

// Stat bonus component thunks (PartA + PartB = FusionBonus + IncenseBonus, exact even when total >= 99)
inline constexpr uintptr_t kFnGetBonusPartA[5] = {
    0x0003C218u, // St
    0x0001B0BDu, // Ma
    0x0002D04Cu, // En
    0x000361FBu, // Ag
    0x00013516u  // Lu
};
inline constexpr uintptr_t kFnGetBonusPartB[5] = {
    0x0001403Du, // St
    0x00032830u, // Ma
    0x00077D2Cu, // En
    0x0006F5B9u, // Ag
    0x000506F0u  // Lu
};

// Incense offsets indexed in UI display order: St(0), Ma(1), En(2), Ag(3), Lu(4)
inline constexpr uintptr_t kOffIncenseByDisplayOrder[5] = {
    kOffIncenseSt,
    kOffIncenseMa,
    kOffIncenseEn,
    kOffIncenseAg,
    kOffIncenseLu
};

// Localized string table lookups (automatically match current game language!)
inline constexpr uintptr_t kFnGetCharaName   = 0x0031E110u; // const char* (int charaId, 0..0x1F3)
inline constexpr uintptr_t kFnGetPersonaName = 0x0031E210u; // const char* (int personaId, 0..100)
inline constexpr uintptr_t kFnGetSkillName   = 0x0031E310u; // const char* (int skillId, 0..699)
inline constexpr uintptr_t kFnGetSkillDesc   = 0x0031E410u; // const char* (int skillId, 0..699, localized desc!)

// CScreenLayoutLayer VTable RVAs observed inside SubmitToRenderQueue
inline constexpr uint32_t kVtblStatusParameter = 0x01BE7D00u; // CSL_InfoMenuPersonaStatusParameter (+0x60)
inline constexpr uint32_t kVtblStatusSkill     = 0x01BE75B8u; // CSL_InfoMenuPersonaStatusSkill     (+0x3158)
inline constexpr uint32_t kVtblStatusDetail    = 0x01BE8F98u; // CSL_InfoMenuStatusDetail           (+0x40)

// Layout subobject offsets & live UI refresh routines (must only be called on game UI thread)
inline constexpr uintptr_t kSubObjStatusParameter = 0x60u;
inline constexpr uintptr_t kSubObjStatusSkill     = 0x3158u;
inline constexpr uintptr_t kSubObjStatusDetail    = 0x40u;

inline constexpr uintptr_t kFnStatusParamGetPersona = 0x00798170u; // void* (void* paramSelf, int personaId)
inline constexpr uintptr_t kFnStatusParamRefresh    = 0x00795E20u; // void  (void* paramSelf)
inline constexpr uintptr_t kFnStatusParamGauges     = 0x00798E30u; // void  (void* paramSelf, int deltaLv)
inline constexpr uintptr_t kFnStatusSkillGetPersona = 0x00793F60u; // void* (void* skillSelf, int personaId)
inline constexpr uintptr_t kFnStatusSkillReload     = 0x0078C430u; // void  (void* skillSelf)

inline constexpr int kMaxPersonaId = 100; // 0..100 (101 entries)
inline constexpr int kMaxCharaId   = 9;   // 0..9   (10 playable/navi slots)
inline constexpr int kMaxSkillId   = 699; // 0..0x2BB (700 slots)
inline constexpr int kSkillSlots   = 8;

} // namespace rva

enum class DetectKind : uint8_t {
    None = 0,
    PersonaStatus = 1,   // Viewing Persona Status screen (Joker or teammate)
    PartyStatus = 2,     // Viewing Party Status Detail (equipped Persona of Joker/teammate)
    VelvetCompendium = 3,// Viewing Velvet Room Compendium
    VelvetFusion = 4     // Viewing Velvet Room Fusion / Result preview
};

struct PersonaSnapshot {
    uintptr_t ptr = 0;
    int16_t personaId = -1;
    uint16_t level = 1;
    uint16_t accumPower = 0;
    int32_t exp = 0;
    uint8_t ownedFlag = 0;
    int16_t baseStats[5]{};    // St, Ma, En, Ag, Lu
    int16_t fusionStats[5]{};  // St, Ma, En, Ag, Lu
    int16_t incenseStats[5]{}; // St, Ma, En, Ag, Lu
    int16_t totalStats[5]{};   // St, Ma, En, Ag, Lu (clamped 0..99)
    int16_t skills[8]{ -1, -1, -1, -1, -1, -1, -1, -1 };
};

enum class SkillCategory : uint8_t {
    Physical = 0, // Phys (0), Gun (1)
    Magic    = 1, // Fire..Almighty (2..10)
    Support  = 2, // Ailment (11), Healing (12), Support (13)
    Passive  = 3, // Passive (kind==1 or icon==14)
    Special  = 4  // BOSS / Enemy-only / Unobtainable / Special
};

struct SkillInfo {
    int id = -1;
    int16_t elemIcon = -1;    // Raw CSkillFixData +0x0E (0..14)
    int8_t skillKind = 0;     // Raw CSkillFixData +0x1C (0=Active, 1=Passive, 2=Special)
    bool isObtainable = false;// True if learnable by any playable Persona (0..100)
    SkillCategory category = SkillCategory::Special;
    std::string name;
    std::string desc;
    std::string searchLower;
};

struct GameStringCache {
    bool loaded = false;
    std::string personaNames[rva::kMaxPersonaId + 1];
    std::string charaNames[rva::kMaxCharaId + 1];
    std::vector<SkillInfo> skills;
    std::string allGlyphText;
};

// All functions below use SEH-guarded plain-C helpers internally and never throw.
bool IsValidPersonaPtr(uintptr_t gameBase, uintptr_t ptr);
uintptr_t GetActivePersonaPtr(uintptr_t gameBase, int personaId);
uintptr_t GetCompendiumPersonaPtr(uintptr_t gameBase, int personaId);
int GetCharaEquippedPersonaId(uintptr_t gameBase, int charaId);

bool ReadPersonaSnapshot(uintptr_t gameBase, uintptr_t personaPtr, PersonaSnapshot& out);

bool WritePersonaStatTotal(uintptr_t gameBase, uintptr_t personaPtr, int statIdx, int targetTotal);
bool WritePersonaIncense(uintptr_t gameBase, uintptr_t personaPtr, int statIdx, int newIncense);
bool WritePersonaLevel(uintptr_t gameBase, uintptr_t personaPtr, int newLevel);
bool WritePersonaAccumPower(uintptr_t gameBase, uintptr_t personaPtr, int newPower);
bool WritePersonaSkill(uintptr_t gameBase, uintptr_t personaPtr, int slotIdx, int skillId);

// Layout resolution & live game-thread UI refresh (called from LayoutObserver on UI thread)
bool ResolveFromStatusParam(uintptr_t gameBase, void* layoutSelf, uintptr_t& outPtr, int& outPersonaId, DetectKind& outKind);
bool ResolveFromStatusSkill(uintptr_t gameBase, void* layoutSelf, uintptr_t& outPtr, int& outPersonaId, DetectKind& outKind);
bool ResolveFromStatusDetail(uintptr_t gameBase, void* layoutSelf, uintptr_t& outPtr, int& outPersonaId, int& outCharaId);

void RefreshStatusParamUi(uintptr_t gameBase, void* layoutSelf);
void RefreshStatusSkillUi(uintptr_t gameBase, void* layoutSelf);

// Populates localized Persona, Character, and Skill names directly from game memory once loaded
bool TryLoadGameStrings(uintptr_t gameBase, GameStringCache& cache);

} // namespace p5s_editor
