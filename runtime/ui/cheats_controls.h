// [XCDE] Shared launcher and F1 Cheats controls (ported from Monado II, MIT; LINUX-120/129).
#pragma once
#include "imgui.h"
#include "i18n.h"  // [XCDE] cheat labels through the embedded UI catalog
#include <algorithm>
#include "../settings.h"
#include "../cheats_options.h"

static inline bool monado_cheat_exploration(Settings *s, int lang) {
    bool changed = false;
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "No fall damage"), &s->cheat_no_fall_damage);
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "High jump (x8)"), &s->cheat_high_jump);  // [XCDE] T276
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Multiplies jump height by 8 through the game's own jump calculation (the community jump code).\nThe jump impulse, collisions and landing are still the game's."));
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "Camera follows jumps"), &s->camera_follow_jump);  // [XCDE] T276
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Raises the field camera with the controlled character's jumps, so a high jump stays in view.\nThe camera controls, collisions and cutscenes are unchanged."));
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "No crystal mining delay"), &s->cheat_mine_no_delay);  // [XCDE] GH-401
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Crystal deposits can be mined again as soon as the mining action ends, with no cooldown pause between attempts.\nThe mining action, the crystals obtained and the deposit respawn time are unchanged."));
    return changed;
}

// [XCDE] Quality-of-life controls: convenience features that give no advantage (no Casual achievements, not gated by
// the cheats master switch). They live on their own tab in both the launcher and the F1 menu.
static inline bool monado_qol_controls(Settings *s, int lang) {
    bool changed = false;
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "Auto-loot enemy drops"), &s->auto_loot_enemy_drops);  // [XCDE] GH-368
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Automatically collects items dropped by defeated enemies without spawning treasure chests on the field.\nChest rarity, drop rates and achievements are unchanged."));
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "Suppress loot notifications"), &s->suppress_loot_notifications);  // [XCDE] GH-368
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Collects enemy chest drops directly into your inventory without interrupting gameplay with the loot window.\nIf an item cannot fit in a full inventory category, the loot window still opens for it."));
    changed |= ImGui::Checkbox(xcde_ui_text(lang, "Overflow inventory stash"), &s->overflow_inventory_stash);  // [XCDE] GH-379
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Stores newly acquired crystals, gems, and equipment in a per-save overflow stash when a category reaches its native 500-slot cap (450 for gems).\nItems automatically move into your bag as space frees up. Native save files remain unchanged."));
    return changed;
}

using CheatSlider = bool (*)(const char *, int *, int, int, const char *, ImGuiSliderFlags);

static inline bool monado_cheat_controls(Settings *s, int lang, CheatSlider slider = nullptr) {
    bool changed = false;
    if (!slider)
        ImGui::TextWrapped("%s", xcde_ui_text(lang, "Enemy health: 0.1x to 20x. Damage, EXP, AP, SP and gold: 0x to 20x. The other multipliers: 1x to 20x. 1x is unchanged."));
    bool *enabled[] = {&s->cheat_damage_dealt, &s->cheat_damage_received, &s->cheat_exp,
                       &s->cheat_ap, &s->cheat_sp, &s->cheat_gold, &s->cheat_enemy_health, &s->cheat_quest_material_drops, &s->cheat_party_affinity,
                       &s->cheat_collectibles, &s->cheat_materials, &s->cheat_collect_range, &s->cheat_affinity_coins,
                       &s->cheat_arts_coins, &s->cheat_valuables, &s->cheat_noponstones};
    int *percent[] = {&s->cheat_damage_dealt_percent, &s->cheat_damage_received_percent, &s->cheat_exp_percent,
                      &s->cheat_ap_percent, &s->cheat_sp_percent, &s->cheat_gold_percent, &s->cheat_enemy_health_percent,
                      &s->cheat_quest_material_drops_percent, &s->cheat_party_affinity_percent,
                      &s->cheat_collectibles_percent, &s->cheat_materials_percent, &s->cheat_collect_range_percent,
                      &s->cheat_affinity_coins_percent, &s->cheat_arts_coins_percent,
                      &s->cheat_valuables_percent, &s->cheat_noponstones_percent};
    const char *labels[] = {xcde_ui_text(lang, "Party damage dealt"),
        xcde_ui_text(lang, "Party damage received"), xcde_ui_text(lang, "EXP gained"),
        xcde_ui_text(lang, "AP gained"), xcde_ui_text(lang, "SP gained"),
        xcde_ui_text(lang, "Gold gained"), xcde_ui_text(lang, "Enemy health"),
        xcde_ui_text(lang, "Quest material drop rate"),
        xcde_ui_text(lang, "Party affinity gained"),
        xcde_ui_text(lang, "Collectibles per pickup"),
        xcde_ui_text(lang, "Enemy chest materials"),
        xcde_ui_text(lang, "Collectible pickup range"),
        xcde_ui_text(lang, "Affinity Coins gained"),
        xcde_ui_text(lang, "Arts Coins gained (Future Connected)"),
        xcde_ui_text(lang, "Valuables gained"),
        xcde_ui_text(lang, "Time Attack Noponstones gained")};
    const int order[] = {XCDE_CHEAT_DAMAGE_DEALT, XCDE_CHEAT_DAMAGE_RECEIVED, XCDE_CHEAT_ENEMY_HEALTH,
                         XCDE_CHEAT_EXP, XCDE_CHEAT_AP, XCDE_CHEAT_SP, XCDE_CHEAT_GOLD, XCDE_CHEAT_QUEST_MATERIAL_DROPS,
                         XCDE_CHEAT_PARTY_AFFINITY, XCDE_CHEAT_AFFINITY_COINS, XCDE_CHEAT_ARTS_COINS, XCDE_CHEAT_NOPONSTONES,
                         XCDE_CHEAT_COLLECTIBLES, XCDE_CHEAT_MATERIALS, XCDE_CHEAT_VALUABLES, XCDE_CHEAT_COLLECT_RANGE};
    for (int i : order) {
        if (i == 0) ImGui::SeparatorText(xcde_ui_text(lang, "Combat"));
        if (i == 2) ImGui::SeparatorText(xcde_ui_text(lang, "Rewards"));
        if (i == XCDE_CHEAT_COLLECTIBLES) ImGui::SeparatorText(xcde_ui_text(lang, "Items"));  // [XCDE] GH-392
        ImGui::PushID(i);
        changed |= ImGui::Checkbox(labels[i], enabled[i]);
        if (i == 6) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Live changes preserve the current HP percentage. Small health bars keep a safety minimum for scripted phases."));
        if (i == XCDE_CHEAT_QUEST_MATERIAL_DROPS) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Boosts normal enemy chest materials still needed for an active quest. Does not change chest rarity."));
        if (i == XCDE_CHEAT_PARTY_AFFINITY) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Boosts new affinity gains between party members. Losses and regional affinity are unchanged."));
        // [XCDE] GH-392
        if (i == XCDE_CHEAT_AFFINITY_COINS) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Multiplies the Affinity Coins from level-ups and story rewards. The 999 cap still applies; whole coins only, rounded down."));
        if (i == XCDE_CHEAT_ARTS_COINS) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Multiplies the Arts Coins earned in Future Connected. The 99 cap still applies."));
        if (i == XCDE_CHEAT_COLLECTIBLES) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Items received from each collection point (the blue orbs). Whole items only: 2x gives 2, 1.5x still gives 1. Stacks still stop at 99."));
        if (i == XCDE_CHEAT_MATERIALS) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Materials from each enemy chest material roll. Whole items only; stacks still stop at 99. Drop chances are unchanged."));
        if (i == XCDE_CHEAT_COLLECT_RANGE) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Multiplies the distance from which a collection point is picked up (normally 2.3 m)."));
        // [XCDE] GH-223
        if (i == XCDE_CHEAT_VALUABLES) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Multiplies valuables received (quest items, ether cylinders, trade goods). Whole items only; stacks still stop at 99."));
        if (i == XCDE_CHEAT_NOPONSTONES) ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Multiplies the Noponstones earned for clearing a Time Attack stage, including its rank bonus. The game's balance cap still applies."));
        ImGui::BeginDisabled(!*enabled[i]);
        float amount_width = ImGui::CalcTextSize("20.00x").x;
        ImGui::SetNextItemWidth(std::max(40.f, std::min(360.f, ImGui::GetContentRegionAvail().x - amount_width -
                                                                   ImGui::GetStyle().ItemInnerSpacing.x)));
        const int minimum = xcde_cheats_minimum_percent(i);
        const auto draw_slider = slider ? slider : ImGui::SliderInt;
        changed |= draw_slider("##multiplier", percent[i], minimum, 2000, "%d%%", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Ctrl-click to type a percentage. Ctrl+arrow adjusts 1%."));
        ImGui::SameLine(); ImGui::Text("%.2fx", *percent[i] / 100.0);
        ImGui::EndDisabled(); ImGui::PopID();
    }
    // [XCDE] GH-392: forced enemy chest tier
    const char *tiers[] = {xcde_ui_text(lang, "Game's roll"), xcde_ui_text(lang, "Always silver"),
                           xcde_ui_text(lang, "Always gold")};
    if (s->cheat_chest_tier < 0 || s->cheat_chest_tier >= XCDE_CHEST_TIER_COUNT) s->cheat_chest_tier = XCDE_CHEST_TIER_NATIVE;
    ImGui::SetNextItemWidth(std::max(40.f, std::min(360.f, ImGui::GetContentRegionAvail().x * 0.6f)));
    changed |= ImGui::Combo(xcde_ui_text(lang, "Enemy chests"), &s->cheat_chest_tier, tiers, XCDE_CHEST_TIER_COUNT);
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Makes every chest a defeated enemy drops silver or gold. Enemies that drop no chest still drop none.\nSilver chests can hold crystals; gold chests can also hold equipment."));
    if (!slider) {
        ImGui::SeparatorText(xcde_ui_text(lang, "Exploration"));
        changed |= monado_cheat_exploration(s, lang);
    }
    ImGui::TextWrapped("%s", xcde_ui_text(lang, "EXP, AP, SP, gold, affinity, coins and items already earned remain in your save after disabling cheats."));
    return changed;
}
