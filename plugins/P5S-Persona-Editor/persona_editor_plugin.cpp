#include "seivelun_plugin_api.h"
#include "p5s_game_api.hpp"

#include <imgui.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace {

using namespace p5s_editor;

const SeivelunHostApi* g_api = nullptr;
std::string g_pluginId = "P5S-Persona-Editor";
uintptr_t g_gameBase = 0;
ImGuiContext* g_boundImGuiCtx = nullptr;

// User options
bool g_autoFollow = true;
bool g_liveUiRefresh = true;

// Pending live UI refreshes (consumed safely on the game UI thread inside OnLayoutSubmit)
std::atomic<bool> g_pendingRefreshParams{false};
std::atomic<bool> g_pendingRefreshSkills{false};

// Auto-detection state written by game UI thread, read by D3D11 Present thread
struct AutoDetectState {
    uintptr_t personaPtr = 0;
    int personaId = -1;
    int charaId = -1;
    DetectKind kind = DetectKind::None;
    int priority = 0; // 3 = StatusParameter, 2 = StatusSkill, 1 = StatusDetail
    uint64_t lastSeenMs = 0;
};

std::mutex g_detectMutex;
AutoDetectState g_detect{};

// Manual fallback selector state
int g_manualCategory = 0; // 0 = Party Equipped, 1 = Owned Active, 2 = Compendium
int g_manualCharaIdx = 0;
int g_manualPersonaId = 0;

// Skill picker popup state
int g_editingSkillSlot = -1;
uintptr_t g_editingSkillPersonaPtr = 0;
int g_skillFilterCat = 0;    // 0=All(default table order), 1=Physical, 2=Magic, 3=Support, 4=Passive, 5=Special/BOSS
int g_skillSubElem = -1;     // -1=All within category, else exact elemIcon (2..10 for Magic, 11..13 for Support)
bool g_hideBossSkills = true;// Default: hide unobtainable/BOSS skills in normal tabs
char g_skillSearchBuf[128]{};

GameStringCache g_strings{};
bool g_glyphsRegistered = false;

// Ensure all UI Chinese characters used by this plugin exist in Seivelun's shared font atlas
constexpr const char* kPluginUiGlyphs =
    "人格面具修改器自动识别当前锁定手动选择实时刷新游戏界面"
    "面具状态页角色天鹅绒房间图鉴合体队伍装备已持有来源"
    "等级蓄积之力五维属性全部重置加成力魔耐速运"
    "技能槽点击切换悬停查看说明空清空选择搜索名称描述未读取有效数据请进入存档后再试"
    "筛选物理攻击魔法辅助被动特殊隐藏不可获取回复异常火冰电风念核祝咒万能枪特项共";

bool IsZh() {
    return g_api && g_api->GetActiveLanguage &&
           g_api->GetActiveLanguage() == SEIVELUN_LANG_ZH_CN;
}

const char* L(const char* zh, const char* en) {
    return IsZh() ? zh : en;
}

std::string ToLowerAscii(const char* s) {
    std::string out;
    if (!s) return out;
    for (; *s; ++s) {
        const unsigned char c = static_cast<unsigned char>(*s);
        out.push_back(c < 0x80u ? static_cast<char>(std::tolower(c)) : static_cast<char>(c));
    }
    return out;
}

bool EnsureImGuiContextBound() {
    if (!g_api || !g_api->GetImGuiContext || !g_api->GetImGuiAllocators) {
        return false;
    }
    auto* ctx = static_cast<ImGuiContext*>(g_api->GetImGuiContext());
    if (!ctx) {
        return false;
    }
    if (ctx != g_boundImGuiCtx) {
        void* allocFn = nullptr;
        void* freeFn = nullptr;
        void* userData = nullptr;
        g_api->GetImGuiAllocators(&allocFn, &freeFn, &userData);
        if (allocFn && freeFn) {
            ImGui::SetAllocatorFunctions(
                reinterpret_cast<ImGuiMemAllocFunc>(allocFn),
                reinterpret_cast<ImGuiMemFreeFunc>(freeFn),
                userData);
        }
        g_boundImGuiCtx = ctx;
    }
    ImGui::SetCurrentContext(ctx);
    return true;
}

void TriggerLiveRefresh(bool params, bool skills) {
    if (!g_liveUiRefresh) return;
    if (params) g_pendingRefreshParams.store(true, std::memory_order_release);
    if (skills) g_pendingRefreshSkills.store(true, std::memory_order_release);
}

void EnsureStringsLoaded() {
    if (!g_strings.loaded && TryLoadGameStrings(g_gameBase, g_strings)) {
        if (!g_glyphsRegistered && g_api && g_api->AddFontGlyphText && !g_strings.allGlyphText.empty()) {
            g_api->AddFontGlyphText(g_strings.allGlyphText.c_str());
            g_glyphsRegistered = true;
        }
        if (g_api && g_api->LogInfo) {
            char msg[160];
            std::snprintf(msg, sizeof(msg),
                          "[PersonaEditor] Loaded localized game strings (%zu skills).",
                          g_strings.skills.size());
            g_api->LogInfo(msg);
        }
    }
}

const char* GetPersonaLabel(int pid, char* fallbackBuf, size_t cap) {
    if (pid >= 0 && pid <= rva::kMaxPersonaId && !g_strings.personaNames[pid].empty()) {
        return g_strings.personaNames[pid].c_str();
    }
    std::snprintf(fallbackBuf, cap, "Persona #%d", pid);
    return fallbackBuf;
}

const char* GetCharaLabel(int cid, char* fallbackBuf, size_t cap) {
    if (cid >= 0 && cid <= rva::kMaxCharaId && !g_strings.charaNames[cid].empty()) {
        return g_strings.charaNames[cid].c_str();
    }
    std::snprintf(fallbackBuf, cap, "Chara #%d", cid);
    return fallbackBuf;
}

const SkillInfo* FindSkillInfo(int skillId) {
    for (const auto& sk : g_strings.skills) {
        if (sk.id == skillId) {
            return &sk;
        }
    }
    return nullptr;
}

// ============================================================================
// Game UI Thread Observer
// ============================================================================

void OnLayoutSubmit(void* layoutSelf, uint32_t vtblRva, void*) {
    if (!layoutSelf || g_gameBase == 0) {
        return;
    }

    if (vtblRva != rva::kVtblStatusParameter &&
        vtblRva != rva::kVtblStatusSkill &&
        vtblRva != rva::kVtblStatusDetail) {
        return;
    }

    // Consume pending live UI refresh requests safely on the game UI thread
    if (vtblRva == rva::kVtblStatusParameter && g_pendingRefreshParams.exchange(false, std::memory_order_acq_rel)) {
        RefreshStatusParamUi(g_gameBase, layoutSelf);
    } else if (vtblRva == rva::kVtblStatusSkill && g_pendingRefreshSkills.exchange(false, std::memory_order_acq_rel)) {
        RefreshStatusSkillUi(g_gameBase, layoutSelf);
    }

    uintptr_t ptr = 0;
    int pid = -1;
    int cid = -1;
    DetectKind kind = DetectKind::None;
    int prio = 0;

    if (vtblRva == rva::kVtblStatusParameter) {
        if (!ResolveFromStatusParam(g_gameBase, layoutSelf, ptr, pid, kind)) return;
        prio = 3;
    } else if (vtblRva == rva::kVtblStatusSkill) {
        if (!ResolveFromStatusSkill(g_gameBase, layoutSelf, ptr, pid, kind)) return;
        prio = 2;
    } else {
        if (!ResolveFromStatusDetail(g_gameBase, layoutSelf, ptr, pid, cid)) return;
        kind = DetectKind::PartyStatus;
        prio = 1;
    }

    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_detectMutex);
    const bool expired = (now - g_detect.lastSeenMs > 120u);
    if (expired || prio >= g_detect.priority) {
        g_detect.personaPtr = ptr;
        g_detect.personaId = pid;
        g_detect.charaId = cid;
        g_detect.kind = kind;
        g_detect.priority = prio;
        g_detect.lastSeenMs = now;
    }
}

bool GetActiveAutoDetect(AutoDetectState& out) {
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_detectMutex);
    if (g_detect.personaPtr != 0 && (now - g_detect.lastSeenMs) <= 350u &&
        IsValidPersonaPtr(g_gameBase, g_detect.personaPtr)) {
        out = g_detect;
        return true;
    }
    return false;
}

// ============================================================================
// ImGui Rendering (Embedded inside Seivelun Mod Loader branch)
// ============================================================================

const char* GetElemShortTag(const SkillInfo& sk) {
    if (sk.category == SkillCategory::Special) return IsZh() ? "特" : "SP";
    switch (sk.elemIcon) {
        case 0:  return IsZh() ? "物" : "Ph";
        case 1:  return IsZh() ? "枪" : "Gn";
        case 2:  return IsZh() ? "火" : "Fi";
        case 3:  return IsZh() ? "冰" : "Ic";
        case 4:  return IsZh() ? "电" : "El";
        case 5:  return IsZh() ? "风" : "Wi";
        case 6:  return IsZh() ? "念" : "Ps";
        case 7:  return IsZh() ? "核" : "Nu";
        case 8:  return IsZh() ? "祝" : "Bl";
        case 9:  return IsZh() ? "咒" : "Cu";
        case 10: return IsZh() ? "万" : "Al";
        case 11: return IsZh() ? "异" : "Ai";
        case 12: return IsZh() ? "回" : "He";
        case 13: return IsZh() ? "辅" : "Su";
        case 14: return IsZh() ? "被" : "Pa";
        default: return IsZh() ? "特" : "SP";
    }
}

void DrawSkillPickerPopup(float s) {
    if (!ImGui::BeginPopup("P5S_SkillPickerPopup")) {
        return;
    }

    ImGui::SetWindowFontScale(s);
    ImGui::Text("%s #%d", L("选择技能 - 槽位", "Select Skill - Slot"), g_editingSkillSlot + 1);
    ImGui::SameLine();
    if (ImGui::SmallButton(L("清空槽位", "Clear Slot"))) {
        if (WritePersonaSkill(g_gameBase, g_editingSkillPersonaPtr, g_editingSkillSlot, -1)) {
            TriggerLiveRefresh(false, true);
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    ImGui::Checkbox(L("隐藏 BOSS/不可获取", "Hide BOSS/Unobtainable"), &g_hideBossSkills);

    auto filterPill = [&](const char* label, int catIdx) {
        const bool active = (g_skillFilterCat == catIdx);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        if (ImGui::SmallButton(label)) {
            if (g_skillFilterCat != catIdx) {
                g_skillFilterCat = catIdx;
                g_skillSubElem = -1;
            }
        }
        if (active) {
            ImGui::PopStyleColor();
        }
    };

    filterPill(L("全部", "All"), 0);         ImGui::SameLine(0.0f, 4.0f * s);
    filterPill(L("物理攻击", "Physical"), 1); ImGui::SameLine(0.0f, 4.0f * s);
    filterPill(L("魔法攻击", "Magic"), 2);    ImGui::SameLine(0.0f, 4.0f * s);
    filterPill(L("辅助", "Support"), 3);     ImGui::SameLine(0.0f, 4.0f * s);
    filterPill(L("被动", "Passive"), 4);     ImGui::SameLine(0.0f, 4.0f * s);
    filterPill(L("特殊/BOSS", "Special/BOSS"), 5);

    auto subElemPill = [&](const char* label, int elemVal) {
        const bool active = (g_skillSubElem == elemVal);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        if (ImGui::SmallButton(label)) {
            g_skillSubElem = elemVal;
        }
        if (active) {
            ImGui::PopStyleColor();
        }
    };

    if (g_skillFilterCat == 2) {
        subElemPill(L("全部", "All"), -1); ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("火", "Fi"), 2);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("冰", "Ic"), 3);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("电", "El"), 4);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("风", "Wi"), 5);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("念", "Ps"), 6);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("核", "Nu"), 7);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("祝", "Bl"), 8);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("咒", "Cu"), 9);     ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("万能", "Alm"), 10);
    } else if (g_skillFilterCat == 3) {
        subElemPill(L("全部", "All"), -1);   ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("回复", "Heal"), 12);  ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("辅助", "Buff"), 13);  ImGui::SameLine(0.0f, 3.0f * s);
        subElemPill(L("异常", "Ail"), 11);
    }

    ImGui::SetNextItemWidth(300.0f * s);
    ImGui::InputTextWithHint("##SkillFilter",
                             L("可选关键字 / ID 筛选...", "Optional keyword / ID filter..."),
                             g_skillSearchBuf, sizeof(g_skillSearchBuf));
    if (g_skillSearchBuf[0] != '\0') {
        ImGui::SameLine(0.0f, 4.0f * s);
        if (ImGui::SmallButton("X##clrFilter")) {
            g_skillSearchBuf[0] = '\0';
        }
    }

    const std::string query = ToLowerAscii(g_skillSearchBuf);
    ImGui::Separator();

    int shownCount = 0;
    ImGui::BeginChild("##SkillList", ImVec2(440.0f * s, 330.0f * s), true);
    for (const auto& sk : g_strings.skills) {
        // Category filter
        if (g_skillFilterCat == 0) {
            if (g_hideBossSkills && !sk.isObtainable) continue;
        } else if (g_skillFilterCat == 5) {
            if (sk.category != SkillCategory::Special) continue;
        } else {
            if (g_hideBossSkills && !sk.isObtainable) continue;
            const SkillCategory wantCat = static_cast<SkillCategory>(g_skillFilterCat - 1);
            if (sk.category != wantCat) continue;
            if (g_skillSubElem >= 0 && sk.elemIcon != g_skillSubElem) continue;
        }

        if (!query.empty() && sk.searchLower.find(query) == std::string::npos) {
            continue;
        }

        ++shownCount;
        char label[256];
        std::snprintf(label, sizeof(label), "[%s] [%03d] %s##sk_%d",
                      GetElemShortTag(sk), sk.id, sk.name.c_str(), sk.id);
        if (ImGui::Selectable(label)) {
            if (WritePersonaSkill(g_gameBase, g_editingSkillPersonaPtr, g_editingSkillSlot, sk.id)) {
                TriggerLiveRefresh(false, true);
            }
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered() && !sk.desc.empty()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(360.0f * s);
            ImGui::TextUnformatted(sk.desc.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }
    ImGui::EndChild();
    ImGui::TextDisabled("%s %d %s", L("共", "Total:"), shownCount, L("项", "skills"));
    ImGui::EndPopup();
}

uintptr_t DrawManualSelector(float s) {
    const char* catNames[] = {
        L("队伍角色装备", "Party Equipped"),
        L("已持有面具", "Owned Personas"),
        L("天鹅绒房间图鉴", "Compendium")
    };
    ImGui::SetNextItemWidth(160.0f * s);
    ImGui::Combo(L("来源", "Source"), &g_manualCategory, catNames, 3);

    char fb[64];
    if (g_manualCategory == 0) {
        const char* preview = GetCharaLabel(g_manualCharaIdx, fb, sizeof(fb));
        ImGui::SetNextItemWidth(220.0f * s);
        if (ImGui::BeginCombo(L("角色", "Character"), preview)) {
            for (int c = 0; c <= rva::kMaxCharaId; ++c) {
                const int eqPid = GetCharaEquippedPersonaId(g_gameBase, c);
                if (eqPid < 0) continue;
                char pFb[64], item[160];
                std::snprintf(item, sizeof(item), "%s - %s##ch_%d",
                              GetCharaLabel(c, fb, sizeof(fb)),
                              GetPersonaLabel(eqPid, pFb, sizeof(pFb)), c);
                if (ImGui::Selectable(item, g_manualCharaIdx == c)) {
                    g_manualCharaIdx = c;
                }
            }
            ImGui::EndCombo();
        }
        const int eqPid = GetCharaEquippedPersonaId(g_gameBase, g_manualCharaIdx);
        return (eqPid >= 0) ? GetActivePersonaPtr(g_gameBase, eqPid) : 0;
    }

    const bool compendium = (g_manualCategory == 2);
    const char* preview = GetPersonaLabel(g_manualPersonaId, fb, sizeof(fb));
    ImGui::SetNextItemWidth(240.0f * s);
    if (ImGui::BeginCombo(L("面具", "Persona"), preview)) {
        for (int pid = 0; pid <= rva::kMaxPersonaId; ++pid) {
            const uintptr_t p = compendium ? GetCompendiumPersonaPtr(g_gameBase, pid)
                                           : GetActivePersonaPtr(g_gameBase, pid);
            if (p == 0) continue;
            PersonaSnapshot tmp{};
            if (!ReadPersonaSnapshot(g_gameBase, p, tmp)) continue;
            if (!compendium && tmp.ownedFlag == 0u) continue;

            char item[160];
            std::snprintf(item, sizeof(item), "[%03d] %s (Lv.%u)##p_%d",
                          pid, GetPersonaLabel(pid, fb, sizeof(fb)),
                          static_cast<unsigned int>(tmp.level), pid);
            if (ImGui::Selectable(item, g_manualPersonaId == pid)) {
                g_manualPersonaId = pid;
            }
        }
        ImGui::EndCombo();
    }
    return compendium ? GetCompendiumPersonaPtr(g_gameBase, g_manualPersonaId)
                      : GetActivePersonaPtr(g_gameBase, g_manualPersonaId);
}

void DrawPersonaEditorBody(uintptr_t personaPtr, float s) {
    PersonaSnapshot snap{};
    if (!ReadPersonaSnapshot(g_gameBase, personaPtr, snap)) {
        ImGui::TextDisabled("%s", L("当前未读取到有效面具数据（请进入存档后再试）。",
                                    "No valid Persona data available (load a save first)."));
        return;
    }

    char fb[64];
    const char* pName = GetPersonaLabel(snap.personaId, fb, sizeof(fb));
    ImGui::Text("%s  (#%d)", pName, static_cast<int>(snap.personaId));
    ImGui::SameLine();
    ImGui::TextDisabled("0x%llX", static_cast<unsigned long long>(snap.ptr));
    ImGui::Separator();

    // --- Level & Accumulated Power ---
    int lv = static_cast<int>(snap.level);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(L("等级", "Level"));
    ImGui::SameLine(86.0f * s);
    if (ImGui::Button("-##lv", ImVec2(24.0f * s, 0.0f)) && lv > 1) {
        if (WritePersonaLevel(g_gameBase, personaPtr, lv - 1)) TriggerLiveRefresh(true, true);
    }
    ImGui::SameLine(0.0f, 3.0f * s);
    ImGui::SetNextItemWidth(135.0f * s);
    if (ImGui::SliderInt("##lvSlider", &lv, 1, 99, "Lv.%d")) {
        if (WritePersonaLevel(g_gameBase, personaPtr, lv)) TriggerLiveRefresh(true, true);
    }
    ImGui::SameLine(0.0f, 3.0f * s);
    if (ImGui::Button("+##lv", ImVec2(24.0f * s, 0.0f)) && lv < 99) {
        if (WritePersonaLevel(g_gameBase, personaPtr, lv + 1)) TriggerLiveRefresh(true, true);
    }
    ImGui::SameLine(0.0f, 6.0f * s);
    if (ImGui::Button("Lv.99")) {
        if (WritePersonaLevel(g_gameBase, personaPtr, 99)) TriggerLiveRefresh(true, true);
    }

    int accPow = static_cast<int>(snap.accumPower);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(L("蓄积之力", "Accum.Pwr"));
    ImGui::SameLine(86.0f * s);
    ImGui::SetNextItemWidth(120.0f * s);
    if (ImGui::InputInt("##accPow", &accPow, 10, 100)) {
        accPow = std::clamp(accPow, 0, 65534);
        WritePersonaAccumPower(g_gameBase, personaPtr, accPow);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("EXP: %d", snap.exp);

    ImGui::Separator();

    // --- 5 Stats (St / Ma / En / Ag / Lu) ---
    ImGui::TextUnformatted(L("五维属性 (1~99)", "Stats (1~99)"));
    ImGui::SameLine();
    if (ImGui::SmallButton(L("全部 99", "All 99"))) {
        for (int i = 0; i < 5; ++i) WritePersonaStatTotal(g_gameBase, personaPtr, i, 99);
        TriggerLiveRefresh(true, false);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(L("重置属性加成", "Reset Bonus"))) {
        for (int i = 0; i < 5; ++i) WritePersonaIncense(g_gameBase, personaPtr, i, 0);
        TriggerLiveRefresh(true, false);
    }

    static const char* kStatZh[5] = { "力 St", "魔 Ma", "耐 En", "速 Ag", "运 Lu" };
    static const char* kStatEn[5] = { "St", "Ma", "En", "Ag", "Lu" };

    for (int i = 0; i < 5; ++i) {
        ImGui::PushID(i);
        const int minVal = std::clamp(static_cast<int>(snap.baseStats[i]) + static_cast<int>(snap.fusionStats[i]), 1, 99);
        int val = std::clamp(static_cast<int>(snap.totalStats[i]), minVal, 99);

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(IsZh() ? kStatZh[i] : kStatEn[i]);
        ImGui::SameLine(56.0f * s);

        if (ImGui::Button("-", ImVec2(22.0f * s, 0.0f)) && val > minVal) {
            if (WritePersonaStatTotal(g_gameBase, personaPtr, i, val - 1)) TriggerLiveRefresh(true, false);
        }
        ImGui::SameLine(0.0f, 3.0f * s);

        ImGui::SetNextItemWidth(135.0f * s);
        if (ImGui::SliderInt("##st", &val, minVal, 99)) {
            if (WritePersonaStatTotal(g_gameBase, personaPtr, i, val)) TriggerLiveRefresh(true, false);
        }
        ImGui::SameLine(0.0f, 3.0f * s);

        if (ImGui::Button("+", ImVec2(22.0f * s, 0.0f)) && val < 99) {
            if (WritePersonaStatTotal(g_gameBase, personaPtr, i, val + 1)) TriggerLiveRefresh(true, false);
        }
        ImGui::SameLine(0.0f, 6.0f * s);
        ImGui::TextDisabled("(%d+%d+%d)",
                            static_cast<int>(snap.baseStats[i]),
                            static_cast<int>(snap.fusionStats[i]),
                            static_cast<int>(snap.incenseStats[i]));
        ImGui::PopID();
    }

    ImGui::Separator();

    // --- 8 Skill Slots ---
    ImGui::TextUnformatted(L("技能槽 (点击切换 / 悬停查看说明)", "Skill Slots (Click to change / Hover for info)"));
    bool openSkillPicker = false;
    for (int slot = 0; slot < rva::kSkillSlots; ++slot) {
        ImGui::PushID(100 + slot);
        const int sid = static_cast<int>(snap.skills[slot]);
        const SkillInfo* info = (sid >= 0) ? FindSkillInfo(sid) : nullptr;

        char btnLabel[192];
        if (sid < 0) {
            std::snprintf(btnLabel, sizeof(btnLabel), "#%d  %s", slot + 1, L("<空槽位>", "<Empty>"));
        } else if (info) {
            std::snprintf(btnLabel, sizeof(btnLabel), "#%d  [%03d] %s", slot + 1, sid, info->name.c_str());
        } else {
            std::snprintf(btnLabel, sizeof(btnLabel), "#%d  Skill #%d", slot + 1, sid);
        }

        if (ImGui::Button(btnLabel, ImVec2(-52.0f * s, 0.0f))) {
            g_editingSkillSlot = slot;
            g_editingSkillPersonaPtr = personaPtr;
            g_skillSearchBuf[0] = '\0';
            openSkillPicker = true;
        }
        if (ImGui::IsItemHovered() && info && !info->desc.empty()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(340.0f * s);
            ImGui::TextUnformatted(info->desc.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        ImGui::SameLine(0.0f, 4.0f * s);
        if (ImGui::Button(L("清空", "Clr"), ImVec2(46.0f * s, 0.0f))) {
            if (WritePersonaSkill(g_gameBase, personaPtr, slot, -1)) {
                TriggerLiveRefresh(false, true);
            }
        }
        ImGui::PopID();
    }

    // Open & render popup at the SAME ID stack scope (outside PushID)!
    if (openSkillPicker) {
        ImGui::OpenPopup("P5S_SkillPickerPopup");
    }
    DrawSkillPickerPopup(s);
}

void DrawEmbeddedEditor(void*) {
    if (!EnsureImGuiContextBound()) return;
    EnsureStringsLoaded();

    const float s = (g_api && g_api->GetUiScale) ? std::clamp(g_api->GetUiScale(), 0.75f, 1.60f) : 1.0f;

    ImGui::Checkbox(L("自动识别当前面具", "Auto-follow Persona screen"), &g_autoFollow);
    ImGui::SameLine();
    ImGui::Checkbox(L("实时刷新游戏界面", "Live UI refresh"), &g_liveUiRefresh);

    AutoDetectState det{};
    const bool hasAuto = GetActiveAutoDetect(det);

    uintptr_t targetPtr = 0;
    if (g_autoFollow && hasAuto) {
        const char* srcTag = L("面具状态页", "Persona Status");
        char tagBuf[96]{};
        if (det.kind == DetectKind::PartyStatus && det.charaId >= 0) {
            char cFb[48];
            std::snprintf(tagBuf, sizeof(tagBuf), "%s - %s",
                          L("角色状态", "Party Status"),
                          GetCharaLabel(det.charaId, cFb, sizeof(cFb)));
            srcTag = tagBuf;
        } else if (det.kind == DetectKind::VelvetCompendium) {
            srcTag = L("天鹅绒房间图鉴", "Velvet Compendium");
        } else if (det.kind == DetectKind::VelvetFusion) {
            srcTag = L("天鹅绒房间合体", "Velvet Fusion");
        }
        ImGui::TextColored(ImVec4(0.30f, 0.92f, 0.50f, 1.0f), "[%s] %s", L("自动锁定", "AUTO"), srcTag);
        targetPtr = det.personaPtr;
    } else {
        ImGui::TextColored(ImVec4(0.96f, 0.76f, 0.28f, 1.0f), "[%s]", L("手动选择", "MANUAL"));
        targetPtr = DrawManualSelector(s);
    }

    ImGui::Separator();
    if (targetPtr != 0) {
        DrawPersonaEditorBody(targetPtr, s);
    } else {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", L("尚未锁定任何面具：打开游戏内「人格面具」或「状态」面板自动识别，或取消勾选上方「自动识别」手动选择。",
                                    "No Persona locked: open Persona/Status menu in-game to auto-detect, or pick manually above."));
        ImGui::PopTextWrapPos();
    }
}

} // namespace

extern "C" {

__declspec(dllexport) bool SeivelunPlugin_Init(const SeivelunHostApi* api, const SeivelunPluginContext* ctx) {
    if (!api || api->apiVersion < SEIVELUN_PLUGIN_API_MIN_VERSION || api->structSize < SEIVELUN_API_SIZE_V1) {
        return false;
    }
    if (!api->isSteamV103 || api->gameBase == 0) {
        if (api->LogWarn) {
            api->LogWarn("[PersonaEditor] Unsupported game binary (requires P5S Steam v1.03); plugin disabled.");
        }
        return false;
    }

    g_api = api;
    g_gameBase = api->gameBase;
    if (ctx && ctx->pluginId && ctx->pluginId[0] != '\0') {
        g_pluginId = ctx->pluginId;
    }

    g_boundImGuiCtx = nullptr;
    g_strings = {};
    g_glyphsRegistered = false;

    if (api->AddFontGlyphText) {
        api->AddFontGlyphText(kPluginUiGlyphs);
    }

    const char* id = g_pluginId.c_str();
    api->RegisterLayoutObserver(id, &OnLayoutSubmit, nullptr);
    api->RegisterMenuSection(id, "面具修改器 / Persona Editor", &DrawEmbeddedEditor, nullptr);

    if (api->LogInfo) {
        api->LogInfo("[PersonaEditor] Initialized for P5S Steam v1.03 (Embedded in Mod Loader, Auto-Detect + Live Refresh).");
    }
    return true;
}

__declspec(dllexport) void SeivelunPlugin_Shutdown(void) {
    if (g_api && g_api->UnregisterAll) {
        g_api->UnregisterAll(g_pluginId.c_str());
    }
    g_boundImGuiCtx = nullptr;
    g_api = nullptr;
    g_gameBase = 0;
}

} // extern "C"
