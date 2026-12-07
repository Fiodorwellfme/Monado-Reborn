// [XCDE] T259/T261: identical profile semantics in both frontends.
#pragma once
#include "imgui.h"
#include "responsive.h"
#include "../quality_policy.h"
#include "../graphics_options.h"
#include "../fps_limiter.h"
static inline bool monado_quality_controls(Settings *s, bool en, void (*after_limiter)(Settings *, bool) = nullptr) {
    XcdeQuality before=xcde_quality_current(s); int old_fps=s->fps, old_lim=s->fps_limiter, old_preset=s->quality_preset;
    static const int k_preset_order[] = {QUALITY_QUALITY, QUALITY_BALANCED, QUALITY_HANDHELD, QUALITY_PERFORMANCE, QUALITY_POTATO, QUALITY_CUSTOM};
    int ui_p = 1; // Balanced
    for (int i = 0; i < 6; i++) if (k_preset_order[i] == s->quality_preset) ui_p = i;
    if (monado_combo(en ? "Quality preset" : "Perfil de calidad", &ui_p,
                     en ? "Quality\0Balanced\0Handheld\0Performance\0Potato\0Custom\0"
                        : "Calidad\0Equilibrado\0Portátil\0Rendimiento\0Patata\0Personalizado\0")) {
        int p = k_preset_order[ui_p];
        if (p==QUALITY_CUSTOM) s->quality_preset=p; else xcde_quality_apply(s,p);
    }
    ImGui::SetItemTooltip("%s", en
        ? "Quality: maxed out (Native, Ultra grass 3x, 2048 px shadows, Ultra LOD, 16x AF).\n"
          "Balanced: project default baseline (Match window, Auto upscaler, High grass 1.7x, Full shadow mask, 16x AF).\n"
          "Handheld: 540-720p dynamic, FSR 3 (FSR 1 fallback), Original grass, 8x AF, SSR/god rays off.\n"
          "Performance: 540-720p dynamic, FSR 3 (FSR 1 fallback), Original grass, Low prop LOD, lighter shadows/effects.\n"
          "Potato: 360-540p dynamic, FSR 1, Low grass, all optional shadows/effects and TAA off.\n"
          "Live options apply immediately; restart-only options (blur, shadow maps/mask, prop LOD) apply on next launch."
        : "Calidad: todo al máximo (Nativo, hierba Ultra 3x, sombras 2048 px, LOD Ultra, AF 16x).\n"
          "Equilibrado: base predeterminada del proyecto (Igual que la ventana, escalado automático, hierba Alta 1,7x, máscara completa, AF 16x).\n"
          "Portátil: dinámica 540-720p, FSR 3 (respaldo FSR 1), hierba Original, AF 8x, SSR/rayos de luz desactivados.\n"
          "Rendimiento: dinámica 540-720p, FSR 3 (respaldo FSR 1), hierba Original, LOD bajo, sombras/efectos más ligeros.\n"
          "Patata: dinámica 360-540p, FSR 1, hierba Baja, todas las sombras/efectos opcionales y TAA desactivados.\n"
          "Los ajustes en vivo se aplican al instante; los marcados \"al reiniciar\" se aplican al próximo inicio.");
    static bool custom_fps_open = false;
    bool is_preset = s->fps==30 || s->fps==60 || s->fps==0 || s->fps==120 || s->fps==144 || s->fps==165;
    if (!is_preset) custom_fps_open = true;
    int target = custom_fps_open ? 4 : s->fps==30 ? 0 : s->fps==60 ? 1 : !s->fps ? 2 : 3;
    if (monado_combo(en ? "Frame rate target" : "Objetivo de FPS", &target,
                     en ? "30 FPS - steady target\0 60 FPS\0Maximum - uncapped, may fluctuate\0Advanced\0Custom\0" :
                          "30 FPS - objetivo estable\0 60 FPS\0Máximo - sin límite, puede fluctuar\0Avanzado\0Personalizado\0")) {
        if (target<3) { custom_fps_open = false; s->fps=target==0 ? 30 : target==1 ? 60 : 0; }
        else if (target==3) { custom_fps_open = false; if (s->fps!=120 && s->fps!=144 && s->fps!=165) s->fps=120; }
        else { custom_fps_open = true; if (s->fps<=0) s->fps=60; }
    }
    if (target==3) {
        int rate=s->fps==144 ? 1 : s->fps==165 ? 2 : 0;
        if (monado_combo(en ? "Advanced FPS" : "FPS avanzados",&rate,"120\0 144\0 165\0")) {
            const int rates[]={120,144,165}; s->fps=rates[rate];
        }
    } else if (target==4) {
        static int custom_edit = 60;
        static bool editing_fps = false;
        if (!editing_fps) custom_edit = s->fps > 0 ? s->fps : 60;
        bool changed = ImGui::InputInt(en ? "Custom FPS (15-1000)" : "FPS personalizados (15-1000)", &custom_edit, 1, 10);
        editing_fps = ImGui::IsItemActive();
        if (ImGui::IsItemDeactivatedAfterEdit() || (changed && !editing_fps)) {
            custom_edit = xcde_fps_clamp(custom_edit > 0 ? custom_edit : XCDE_FPS_MIN);
            s->fps = custom_edit;
        }
        ImGui::SetItemTooltip("%s", en ? "Type any integer from 15 to 1000 and press Enter (or use -/+). Applies live."
                                       : "Escribe cualquier valor entre 15 y 1000 y pulsa Intro (o usa -/+). Se aplica al instante.");
    }
    int lim = xcde_fps_limiter_valid(s->fps_limiter);
    if (monado_combo(en ? "FPS limiter" : "Limitador de FPS", &lim,
                     en ? "Default (game limiter)\0Early (RTSS / MangoHud style)\0" :
                          "Predeterminado (limitador del juego)\0Temprano (estilo RTSS / MangoHud)\0")) {
        s->fps_limiter = lim;
    }
    ImGui::SetItemTooltip("%s", en
        ? "Default: uses the game's own limiter.\n"
          "Early: RTSS / MangoHud style host limiter before each frame (fixed-cadence sleep + spin) for flatter frame times and lower latency. Applies live."
        : "Predeterminado: usa el limitador del juego.\n"
          "Temprano: limitador del host estilo RTSS / MangoHud antes de cada frame (espera fija + spin) para tiempos más estables y menor latencia. Se aplica al instante.");
    if (after_limiter) after_limiter(s, en);
    ImGui::TextWrapped("%s",en ? "Targets depend on hardware. Frame rate changes apply live (F1); some preset options (blur, shadow maps/mask, prop LOD) apply on restart." :
                       "El objetivo depende del equipo. Los FPS se aplican en vivo (F1); algunos ajustes de perfil (desenfoque, mapas/máscara de sombras, LOD) se aplican al reiniciar.");
    if (s->res_mode==RES_DYNAMIC && s->dynamic_max_height)
        ImGui::Text(en ? "Internal range: %d-%dp (capped by output)" : "Rango interno: %d-%dp (limitado por la salida)",s->dynamic_min_height,s->dynamic_max_height);
    if (s->res_mode==RES_DYNAMIC && ImGui::CollapsingHeader(en ? "Dynamic resolution limits" : "Límites de resolución dinamica")) {
        bool changed=ImGui::InputInt(en ? "Minimum height (0: auto)" : "Altura mínima (0: auto)",&s->dynamic_min_height,90);
        changed|=ImGui::InputInt(en ? "Maximum height (0: output)" : "Altura máxima (0: salida)",&s->dynamic_max_height,90);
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
static inline const char *monado_gfx_tooltip(int i, bool en) {
    switch (i) {
    case GFX_SHADOWS: return en ? "Off removes dynamic shadow shading (cloud shadows too); baked shading stays."
                                : "Desactivado quita el sombreado dinámico (también las sombras de nubes); el sombreado precalculado se queda.";
    case GFX_SHADOW_MAPS: return en ? "Cascade shadow-map resolution. 2048 px: four times the original texels."
                                    : "Resolución de los mapas de sombras en cascada. 2048 px: cuatro veces los texels originales.";
    case GFX_SHADOW_DISTANCE: return en ? "Extends shadow cascade coverage further into open areas (applies live). Best paired with 2048 px shadow maps."
                                        : "Extiende el alcance de las cascadas de sombras en zonas abiertas (en vivo). Recomendado con mapas de 2048 px.";
    case GFX_SHADOW_FILTER: return en ? "Upgrades shadow-map sampling with rotated-disk PCF soft filtering (applies live)."
                                      : "Mejora el filtrado de sombras con PCF suave en disco rotado (en vivo).";
    case GFX_CLOUD: return en ? "Shadows Off takes priority over this setting." : "Sombras Desactivado tiene prioridad sobre este ajuste.";
    case GFX_PROP_LOD: return en ? "Intermediate mesh-LOD transitions of recognized trees, ivy and rocks only; final distances stay."
                                 : "Solo las transiciones intermedias de LOD de árboles, hiedra y rocas reconocidos; las distancias finales no cambian.";
    case GFX_ACTOR_DISTANCE: return en ? "Scales the known monster visibility thresholds live. NPC coverage is still under investigation.\n"
                                             "3x keeps many more monsters loaded and simulated: very CPU heavy."
                                        : "Ajusta en tiempo real los umbrales de visibilidad de monstruos identificados. Los PNJ siguen en investigación.\n"
                                          "3x mantiene cargados y simulados muchos más monstruos: muy exigente para la CPU.";
    case GFX_BLOOM: return en ? "Enhanced uses a wider bloom filter to reduce shimmer in motion."
                               : "Mejorado usa un filtro de bloom más amplio para reducir el parpadeo en movimiento.";
    case GFX_AO: return en ? "Original / Off / On: the game's temporal SSAO. Classic: its per-frame SSAO, without the faint trail\n"
                             "behind thin objects (ropes, railings) while the camera moves."
                           : "Original / Desactivado / Activado: el SSAO temporal del juego. Clásica: su SSAO por frame, sin la estela\n"
                             "tenue detrás de objetos finos (cuerdas, barandillas) al mover la cámara.";
    default: return nullptr;
    }
}
static inline bool monado_gfx_group(GraphicsOptions *o, const int *ids, int n, bool en, float width = 0) {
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
            items[v] = gfx_display_lang(i, value, en);
            if (value == current) selected = v;
        }
        if (width > 0) ImGui::SetNextItemWidth(width);
        if (monado_combo(gfx_label(i, en), &selected, items, gfx_count(i))) {
            o->value[i] = order ? order[selected] : selected;
            changed = true;
        }
        if (const char *tip = monado_gfx_tooltip(i, en)) ImGui::SetItemTooltip("%s", tip);
    }
    return changed;
}
template <int N> static inline bool monado_gfx_group(GraphicsOptions *o, const int (&ids)[N], bool en, float width = 0) {
    return monado_gfx_group(o, ids, N, en, width);
}
