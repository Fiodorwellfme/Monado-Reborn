// [XCDE] T259/T261: identical profile semantics in both frontends.
#pragma once
#include "imgui.h"
#include "responsive.h"
#include "i18n.h"  // [XCDE] labels/values through the embedded UI catalog
#include "../quality_policy.h"
#include "../graphics_options.h"
#include "../fps_limiter.h"
static inline bool monado_quality_controls(Settings *s, int lang, void (*after_limiter)(Settings *, int) = nullptr) {
    XcdeQuality before=xcde_quality_current(s); int old_fps=s->fps, old_lim=s->fps_limiter, old_preset=s->quality_preset;
    static const int k_preset_order[] = {QUALITY_QUALITY, QUALITY_BALANCED, QUALITY_HANDHELD, QUALITY_PERFORMANCE, QUALITY_POTATO, QUALITY_CUSTOM};
    int ui_p = 1; // Balanced
    for (int i = 0; i < 6; i++) if (k_preset_order[i] == s->quality_preset) ui_p = i;
    // (ctx "preset": the catalog search stops at the list's first embedded NUL, where it collides with the
    // bare "Quality" msgid; ctx is the only thing that distinguishes the list entry from it.)
    if (monado_combo(xcde_ui_text(lang, "Quality preset"), &ui_p,
                     xcde_ui_text_ctx(lang, "Quality\000Balanced\000Handheld\000Performance\000Potato\000Custom\000", "preset"))) {
        if (ui_p >= 0 && ui_p < 6) {
            int p = k_preset_order[ui_p];
            if (p==QUALITY_CUSTOM) s->quality_preset=p; else xcde_quality_apply(s,p);
        }
    }
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Quality: maxed out (Native, Ultra grass 3x, 2048 px shadows, Ultra LOD, 16x AF).\nBalanced: project default baseline (Match window, Auto upscaler, High grass 1.7x, Full shadow mask, 16x AF).\nHandheld: 540-720p dynamic, FSR 3 (FSR 1 fallback), Original grass, 8x AF, SSR/god rays off.\nPerformance: 540-720p dynamic, FSR 3 (FSR 1 fallback), Original grass, Low prop LOD, lighter shadows/effects.\nPotato: 360-540p dynamic, FSR 1, Low grass, all optional shadows/effects and TAA off.\nLive options apply immediately; restart-only options (blur, shadow maps/mask, prop LOD) apply on next launch."));
    static bool custom_fps_open = false;
    bool is_preset = s->fps==30 || s->fps==60 || s->fps==0 || s->fps==120 || s->fps==144 || s->fps==165;
    if (!is_preset) custom_fps_open = true;
    int target = custom_fps_open ? 4 : s->fps==30 ? 0 : s->fps==60 ? 1 : !s->fps ? 2 : 3;
    if (monado_combo(xcde_ui_text(lang, "Frame rate target"), &target,
                     xcde_ui_text(lang, "30 FPS - steady target\000 60 FPS\000Maximum - uncapped, may fluctuate\000Advanced\000Custom\000"))) {
        if (target<3) { custom_fps_open = false; s->fps=target==0 ? 30 : target==1 ? 60 : 0; }
        else if (target==3) { custom_fps_open = false; if (s->fps!=120 && s->fps!=144 && s->fps!=165) s->fps=120; }
        else { custom_fps_open = true; if (s->fps<=0) s->fps=60; }
    }
    if (target==3) {
        int rate=s->fps==144 ? 1 : s->fps==165 ? 2 : 0;
        if (monado_combo(xcde_ui_text(lang, "Advanced FPS"),&rate,"120\0 144\0 165\0")) {
            const int rates[]={120,144,165}; s->fps=rates[rate];
        }
    } else if (target==4) {
        static int custom_edit = 60;
        static bool editing_fps = false;
        if (!editing_fps) custom_edit = s->fps > 0 ? s->fps : 60;
        bool changed = ImGui::InputInt(xcde_ui_text(lang, "Custom FPS (15-1000)"), &custom_edit, 1, 10);
        editing_fps = ImGui::IsItemActive();
        if (ImGui::IsItemDeactivatedAfterEdit() || (changed && !editing_fps)) {
            custom_edit = xcde_fps_clamp(custom_edit > 0 ? custom_edit : XCDE_FPS_MIN);
            s->fps = custom_edit;
        }
        ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Type any integer from 15 to 1000 and press Enter (or use -/+). Applies live."));
    }
    int lim = xcde_fps_limiter_valid(s->fps_limiter);
    if (monado_combo(xcde_ui_text(lang, "FPS limiter"), &lim,
                     xcde_ui_text(lang, "Default (game limiter)\000Early (RTSS / MangoHud style)\000"))) {
        s->fps_limiter = lim;
    }
    ImGui::SetItemTooltip("%s", xcde_ui_text(lang, "Default: uses the game's own limiter.\nEarly: RTSS / MangoHud style host limiter before each frame (fixed-cadence sleep + spin) for flatter frame times and lower latency. Applies live."));
    if (after_limiter) after_limiter(s, lang);
    ImGui::TextWrapped("%s",xcde_ui_text(lang, "Targets depend on hardware. Frame rate changes apply live (F1); some preset options (blur, shadow maps/mask, prop LOD) apply on restart."));
    if (s->res_mode==RES_DYNAMIC && s->dynamic_max_height)
        ImGui::Text(xcde_ui_text(lang, "Internal range: %d-%dp (capped by output)"),s->dynamic_min_height,s->dynamic_max_height);
    if (s->res_mode==RES_DYNAMIC && ImGui::CollapsingHeader(xcde_ui_text(lang, "Dynamic resolution limits"))) {
        bool changed=ImGui::InputInt(xcde_ui_text(lang, "Minimum height (0: auto)"),&s->dynamic_min_height,90);
        changed|=ImGui::InputInt(xcde_ui_text(lang, "Maximum height (0: output)"),&s->dynamic_max_height,90);
        if (changed) {
            if (s->dynamic_min_height<0) s->dynamic_min_height=0;
            if (s->dynamic_max_height<0) s->dynamic_max_height=0;
            if (s->dynamic_min_height>4320) s->dynamic_min_height=4320;
            if (s->dynamic_max_height>4320) s->dynamic_max_height=4320;
            if (s->dynamic_max_height && s->dynamic_min_height>s->dynamic_max_height) s->dynamic_min_height=s->dynamic_max_height;
            s->quality_preset=QUALITY_CUSTOM;
        }
    }
    return old_fps!=s->fps || old_lim!=s->fps_limiter || old_preset!=s->quality_preset || !xcde_quality_equal(before,xcde_quality_current(s));
}
// [XCDE] One combo per graphics option (graphics_options.h groups), shared by the launcher and F1: the effects that
// used to have a second, checkbox switch under "Experimental cosmetic reductions" now live only here.
static inline const char *monado_gfx_tooltip(int i, int lang) {
    switch (i) {
    case GFX_SHADOWS: return xcde_ui_text(lang, "Off removes dynamic shadow shading (cloud shadows too); baked shading stays.");
    case GFX_SHADOW_MAPS: return xcde_ui_text(lang, "Cascade shadow-map resolution. 2048 px: four times the original texels.");
    case GFX_SHADOW_DISTANCE: return xcde_ui_text(lang, "Extends shadow cascade coverage further into open areas (applies live). Best paired with 2048 px shadow maps.");
    case GFX_SHADOW_FILTER: return xcde_ui_text(lang, "Upgrades shadow-map sampling with rotated-disk PCF soft filtering (applies live).");
    case GFX_CLOUD: return xcde_ui_text(lang, "Shadows Off takes priority over this setting.");
    case GFX_PROP_LOD: return xcde_ui_text(lang, "Intermediate mesh-LOD transitions of recognized trees, ivy and rocks only; final distances stay.");
    case GFX_ACTOR_DISTANCE: return xcde_ui_text(lang, "Scales the known monster visibility thresholds live. NPC coverage is still under investigation.\n3x keeps many more monsters loaded and simulated: very CPU heavy.");
    case GFX_BLOOM: return xcde_ui_text(lang, "Enhanced uses a wider bloom filter to reduce shimmer in motion.");
    case GFX_AO: return xcde_ui_text(lang, "Original / Off / On: the game's temporal SSAO. Classic: its per-frame SSAO, without the faint trail\nbehind thin objects (ropes, railings) while the camera moves.");
    default: return nullptr;
    }
}
static inline bool monado_gfx_group(GraphicsOptions *o, const int *ids, int n, int lang, float width = 0) {
    bool changed = false;
    for (int k = 0; k < n; k++) {
        int i = ids[k];
        const char *items[5];
        // [XCDE] T283: display Off first without changing persisted values.
        const int bloom_order[] = {GFX_BLOOM_OFF, GFX_BLOOM_ORIGINAL, GFX_BLOOM_ENHANCED};
        const int actor_order[] = {1, 0, 2, 3};
        const int *order = i == GFX_BLOOM ? bloom_order : i == GFX_ACTOR_DISTANCE ? actor_order : nullptr;
        int current = gfx_normalize(i, o->value[i]);
        int selected = current;
        for (int v = 0; v < gfx_count(i); v++) {
            int value = order ? order[v] : v;
            items[v] = xcde_ui_text(lang, gfx_display(i, value));
            if (value == current) selected = v;
        }
        // PushID(i): a translated label is the combo's ID unless compact, and translated labels can collide
        // (RU once rendered both "God rays" and "Light shafts" as "Лучи света"), giving two combos one ID.
        ImGui::PushID(i);
        if (width > 0) ImGui::SetNextItemWidth(width);
        if (monado_combo(xcde_ui_text(lang, gfx_labels[i]), &selected, items, gfx_count(i))) {
            o->value[i] = order ? order[selected] : selected;
            changed = true;
        }
        if (const char *tip = monado_gfx_tooltip(i, lang)) ImGui::SetItemTooltip("%s", tip);
        ImGui::PopID();
    }
    return changed;
}
template <int N> static inline bool monado_gfx_group(GraphicsOptions *o, const int (&ids)[N], int lang, float width = 0) {
    return monado_gfx_group(o, ids, N, lang, width);
}
