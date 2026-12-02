#pragma once

// The render thread records the same rectangles it uses to classify HUD draws.
struct HudPreviewHit {
    float box[4];
    HudScaleGroup group;
};

static bool hud_preview_open;
static int hud_preview_scale;
static uint32_t hud_preview_disabled;
static uint64_t hud_hit_frame, hud_present_frame;
static HudPreviewHit hud_hits[2048];
static unsigned hud_hit_count;
static float hud_view[4], hud_crop[4];
static bool hud_flip, hud_visible;
static uint32_t hud_selected;
static bool hud_selecting, hud_select_add;
static ImVec2 hud_select_start;
static constexpr char hud_default_preset_name[] = "Default";
static HudPreset hud_presets[HUD_PRESET_LIMIT];
static unsigned hud_preset_count;
static char hud_preset_name[HUD_PRESET_NAME_CAP];
static bool hud_preset_save_failed;

extern "C" bool menu_hud_preview_active(void) { return open_ && hud_preview_open; }
extern "C" int menu_hud_preview_scale(void) { return hud_preview_scale; }
extern "C" uint32_t menu_hud_preview_disabled(void) { return hud_preview_disabled; }

extern "C" void menu_hud_preview_hit(uint64_t frame, unsigned group, const float box[4]) {
    if (frame != hud_hit_frame) {
        hud_hit_frame = frame;
        hud_hit_count = 0;
    }
    if (hud_hit_count == IM_ARRAYSIZE(hud_hits)) return;
    HudPreviewHit &hit = hud_hits[hud_hit_count++];
    memcpy(hit.box, box, sizeof hit.box);
    hit.group = (HudScaleGroup)group;
}

extern "C" void menu_hud_preview_present(uint64_t frame, float x, float y, float w, float h,
                                         const float crop[4], bool flip, bool visible) {
    hud_present_frame = frame;
    hud_view[0] = x;
    hud_view[1] = y;
    hud_view[2] = w;
    hud_view[3] = h;
    memcpy(hud_crop, crop, sizeof hud_crop);
    hud_flip = flip;
    hud_visible = visible;
}

static void hud_preview_begin() {
    hud_preview_scale = ui_scale_percent(g_settings.ui_scale);
    hud_preview_disabled = g_settings.hud_scale_disabled;
    hud_hit_count = 0;
    hud_selected = 0;
    hud_preset_count = settings_load_hud_presets(hud_presets);
    hud_selecting = false;
    hud_visible = false;
    hud_preview_open = true;
}

// Local-only controls. Event requests are atomic; ImGui and the frame latch
// are owned by the render thread.
static std::atomic<bool> hud_debug_enabled, hud_debug_step;
static std::atomic<uint64_t> hud_debug_space_since;
static bool hud_debug_started, hud_debug_capture, hud_debug_refresh;
static uint64_t hud_debug_next_frame_ns;

extern "C" bool menu_hud_debug_begin(void) {
    if (!hud_debug_enabled || hud_debug_started) return false;
    hud_debug_capture = false;
    hud_debug_refresh = false;
    hud_debug_next_frame_ns = 0;
    hud_debug_started = true;
    open_ = true;
    hud_preview_begin();
    return true;
}

extern "C" bool menu_hud_debug_active(void) {
    if (!hud_debug_enabled || !open_ || !hud_preview_open) {
        hud_debug_started = false;
        hud_debug_enabled = false;
        return false;
    }
    return hud_debug_started;
}

extern "C" bool menu_hud_debug_advance(uint64_t now_ns, bool *capture) {
    *capture = hud_debug_capture;
    hud_debug_capture = false;
    const uint64_t down_at = hud_debug_space_since.load();
    const bool held = down_at && now_ns >= down_at + 250000000;
    const bool pressed = hud_debug_step.exchange(false);
    const bool refresh = hud_debug_refresh;
    hud_debug_refresh = false;
    if (!*capture && !refresh && !pressed && !(held && now_ns >= hud_debug_next_frame_ns)) return false;
    hud_debug_next_frame_ns = now_ns + 100000000;
    return true;
}

static void hud_preview_pick(bool en, float top, float bottom) {
    if (!hud_visible || hud_present_frame != hud_hit_frame || !hud_hit_count ||
        hud_crop[2] <= 0 || hud_crop[3] <= 0 || hud_view[2] <= 0 || hud_view[3] <= 0) {
        hud_selecting = false;
        return;
    }
    const ImGuiIO &io = ImGui::GetIO();
    const ImVec2 mouse = io.MousePos;
    const ImVec2 scene_min(hud_view[0], fmaxf(hud_view[1], top));
    const ImVec2 scene_max(hud_view[0] + hud_view[2], fminf(hud_view[1] + hud_view[3], bottom));
    const bool inside = mouse.x >= scene_min.x && mouse.x <= scene_max.x &&
                        mouse.y >= scene_min.y && mouse.y <= scene_max.y;
    if (inside && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        hud_selecting = true;
        hud_select_add = io.KeyCtrl || io.KeyShift;
        hud_select_start = mouse;
    }
    const bool dragging = hud_selecting && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
    const bool released = hud_selecting && ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    const bool marquee = dragging || (released &&
        (fabsf(mouse.x - hud_select_start.x) > io.MouseDragThreshold ||
         fabsf(mouse.y - hud_select_start.y) > io.MouseDragThreshold));
    const ImVec2 drag_min(fmaxf(scene_min.x, fminf(mouse.x, hud_select_start.x)),
                          fmaxf(scene_min.y, fminf(mouse.y, hud_select_start.y)));
    const ImVec2 drag_max(fminf(scene_max.x, fmaxf(mouse.x, hud_select_start.x)),
                          fminf(scene_max.y, fmaxf(mouse.y, hud_select_start.y)));
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const HudPreviewHit *best = nullptr;
    float best_area = 2.0f;
    uint32_t covered = 0;
    for (unsigned i = 0; i < hud_hit_count; ++i) {
        const HudPreviewHit &hit = hud_hits[i];
        const float x0 = hud_view[0] + (hit.box[0] - hud_crop[0]) * hud_view[2] / hud_crop[2];
        const float x1 = hud_view[0] + (hit.box[2] - hud_crop[0]) * hud_view[2] / hud_crop[2];
        const float y0 = (hit.box[1] - hud_crop[1]) / hud_crop[3];
        const float y1 = (hit.box[3] - hud_crop[1]) / hud_crop[3];
        const ImVec2 lo(fmaxf(scene_min.x, x0),
                        fmaxf(scene_min.y, hud_view[1] + (hud_flip ? 1 - y1 : y0) * hud_view[3]));
        const ImVec2 hi(fminf(scene_max.x, x1),
                        fminf(scene_max.y, hud_view[1] + (hud_flip ? 1 - y0 : y1) * hud_view[3]));
        if (hi.x <= lo.x || hi.y <= lo.y) continue;
        const uint32_t bit = 1u << hit.group;
        const bool intersects = marquee && lo.x <= drag_max.x && hi.x >= drag_min.x &&
                                lo.y <= drag_max.y && hi.y >= drag_min.y;
        if (intersects) covered |= bit;
        if (intersects || ((hud_selected & bit) && (!marquee || hud_select_add)))
            draw->AddRect(lo, hi, IM_COL32(105, 207, 255, 220));
        if (!inside || mouse.x < lo.x || mouse.x > hi.x || mouse.y < lo.y || mouse.y > hi.y)
            continue;
        const float area = (hit.box[2] - hit.box[0]) * (hit.box[3] - hit.box[1]);
        if (area <= best_area) {
            best = &hit;
            best_area = area;
        }
    }
    if (marquee) {
        draw->AddRectFilled(drag_min, drag_max, IM_COL32(105, 207, 255, 35));
        draw->AddRect(drag_min, drag_max, IM_COL32(105, 207, 255, 220));
    }
    if (released) {
        const uint32_t selected = marquee ? covered : best ? 1u << best->group : 0;
        hud_selected = hud_select_add ? hud_selected | selected : selected;
        hud_selecting = false;
    }
    if (!best || marquee) return;

    static const char *const names[][2] = {
        {"Party HUD", "Grupo"}, {"Minimap and clock", "Minimapa y reloj"},
        {"Command hints", "Controles"}, {"Enemy bar", "Barra del enemigo"},
        {"Arts palette", "Paleta de artes"}, {"Warning", "Aviso"},
        {"Story Memo", "Nota de historia"}, {"Affinity Change", "Cambio de afinidad"},
        {"Vision cards", "Tarjetas de visión"}, {"Battle timing prompt", "Indicador de combate"},
        {"Chance", "Oportunidad"}, {"Other HUD prompts", "Otros avisos del HUD"},
        {"Landmark", "Lugar emblemático"}, {"Achievement and item notifications", "Avisos de logros y objetos"},
        {"World markers", "Marcadores del mundo"}, {"Enemy markers", "Marcadores de enemigos"},
        {"Target reticle", "Retícula de objetivo"}, {"Aggro indicators", "Indicadores de alerta"},
        {"Enemy buffs and debuffs", "Efectos del enemigo"}, {"Overhead HP bars", "Barras de vida flotantes"},
        {"Floating combat text", "Texto de combate flotante"},
        {"Interaction prompts and labels", "Acciones y nombres de interacción"},
        {"Items window", "Ventana de objetos"},
        {"Time-of-day notice", "Aviso de hora del día"},
        {"NPC speech bubbles", "Bocadillos de diálogo"},
        {"NPC names and markers", "Nombres y marcadores de PNJ"},
        {"Spell target indicators", "Indicadores de objetivo de artes"},
        {"Auto-save", "Guardado automático"},
    };
    static_assert(IM_ARRAYSIZE(names) == HUD_SCALE_GROUP_COUNT);
    const bool scaled = hud_scale_group_enabled(hud_preview_disabled, best->group);
    ImGui::SetTooltip("%s\n%s", names[best->group][!en],
                      scaled ? (en ? "Follows HUD scale" : "Sigue la escala del HUD")
                             : (en ? "Native size" : "Tamaño original"));
}

static void hud_preview_set_scale(uint32_t groups, bool custom) {
    const uint32_t previous = hud_preview_disabled;
    for (unsigned group = 0; group < HUD_SCALE_GROUP_COUNT; ++group) {
        const uint32_t bit = 1u << group;
        if ((groups & bit) &&
            hud_scale_group_enabled(hud_preview_disabled, (HudScaleGroup)group) != custom)
            hud_preview_disabled ^= bit;
    }
    if (hud_debug_started && hud_preview_disabled != previous) hud_debug_refresh = true;
}

static void hud_preview_load_preset(const HudPreset &preset) {
    hud_preview_disabled = preset.overrides;
    if (hud_debug_started) hud_debug_refresh = true;
}

static void hud_preview_preset_picker(bool en, float width) {
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##hud_presets", en ? "Load preset" : "Cargar preajuste")) {
        if (ImGui::Selectable(en ? "Default" : "Predeterminado"))
            hud_preview_set_scale(HUD_SCALE_DISABLED_MASK, true);
        for (unsigned i = 0; i < hud_preset_count; ++i) {
            ImGui::PushID((int)i);
            // Keep the label literal, including names with ImGui ID delimiters.
            const ImVec2 label = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##preset", false, 0, ImVec2(0, ImGui::GetTextLineHeight())))
                hud_preview_load_preset(hud_presets[i]);
            ImGui::GetWindowDrawList()->AddText(label, ImGui::GetColorU32(ImGuiCol_Text), hud_presets[i].name);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
}

static void hud_preview_save_preset(bool en) {
    if (ImGui::Button(en ? "Save preset" : "Guardar preajuste")) {
        hud_preset_name[0] = 0;
        hud_preset_save_failed = false;
        ImGui::OpenPopup("##save_hud_preset");
    }
    if (!ImGui::BeginPopupModal("##save_hud_preset", nullptr, ImGuiWindowFlags_AlwaysAutoResize |
                              ImGuiWindowFlags_NoTitleBar))
        return;
    ImGui::InputText(en ? "Preset name" : "Nombre del preajuste", hud_preset_name, sizeof hud_preset_name);
    HudPreset preset = {{0}, hud_preview_disabled};
    const char *name = hud_preset_name;
    while (*name == ' ') ++name;
    size_t length = strlen(name);
    while (length && name[length - 1] == ' ') --length;
    memcpy(preset.name, name, length);
    unsigned index = 0;
    while (index < hud_preset_count && strcmp(hud_presets[index].name, preset.name)) ++index;
    const bool replacing = index < hud_preset_count;
    const bool valid = length && !strpbrk(preset.name, "\t\r\n") &&
        strcmp(preset.name, hud_default_preset_name) && (replacing || index < HUD_PRESET_LIMIT);
    ImGui::BeginDisabled(!valid);
    if (ImGui::Button(replacing ? (en ? "Replace preset" : "Reemplazar preajuste") :
                                  (en ? "Save" : "Guardar"))) {
        const HudPreset previous = hud_presets[index];
        hud_presets[index] = preset;
        const unsigned count = hud_preset_count + !replacing;
        if (settings_save_hud_presets(hud_presets, count)) {
            hud_preset_count = count;
            ImGui::CloseCurrentPopup();
        } else {
            hud_presets[index] = previous;
            hud_preset_save_failed = true;
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(en ? "Cancel" : "Cancelar")) ImGui::CloseCurrentPopup();
    if (hud_preset_save_failed)
        ImGui::TextUnformatted(en ? "Could not save preset." : "No se pudo guardar el preajuste.");
    ImGui::EndPopup();
}

static void hud_preview_render() {
    const bool en = g_settings.ui_lang == 1;
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("##hud_scale_preview", nullptr, flags)) {
        ImGui::TextUnformatted(en ? "Configure HUD scaling" : "Configurar escala del HUD");
        ImGui::TextDisabled("%s", en ? "Click to select. Drag, Ctrl-click, or Shift-click to select multiple elements."
                                    : "Pulsa para seleccionar. Arrastra o usa Ctrl o Mayús para seleccionar varios elementos.");
        if (hud_debug_started) {
            const char *save = en ? "Save debug frame" : "Guardar fotograma de depuración";
            const char *hint = en ? "Hold space to advance gameplay" : "Mantén Espacio para avanzar la partida";
            const ImGuiStyle &style = ImGui::GetStyle();
            const float button_width = ImGui::CalcTextSize(save).x + 2 * style.FramePadding.x;
            const float width = ImGui::CalcTextSize(hint).x + style.ItemSpacing.x + button_width;
            const float right = vp->Size.x - style.WindowPadding.x;
            ImGui::SetCursorPos(ImVec2(right - width, style.WindowPadding.y));
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", hint);
            ImGui::SameLine();
            if (ImGui::Button(save)) hud_debug_capture = true;
        }

        const float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().WindowPadding.y;
        if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
            hud_selecting = false;
        else
            hud_preview_pick(en, vp->Pos.y, vp->Pos.y + vp->Size.y);
        ImGui::SetCursorPosY(vp->Size.y * 0.30f);
        hud_preview_preset_picker(en, vp->Size.x * 0.13f);
        ImGui::BeginDisabled(!hud_selected);
        if (ImGui::Button(en ? "Custom scaling" : "Escala personalizada"))
            hud_preview_set_scale(hud_selected, true);
        if (ImGui::Button(en ? "Native scaling" : "Escala nativa"))
            hud_preview_set_scale(hud_selected, false);
        ImGui::EndDisabled();
        ImGui::Button(en ? "Scale everything" : "Escalar todo");
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            hud_preview_set_scale(HUD_SCALE_DISABLED_MASK, true);
        ImGui::SetItemTooltip("%s", en ? "Double-click to scale every HUD group."
                                       : "Haz doble clic para escalar todos los grupos del HUD.");
        ImGui::Button(en ? "Scale nothing" : "No escalar nada");
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            hud_preview_set_scale(HUD_SCALE_DISABLED_MASK, false);
        ImGui::SetItemTooltip("%s", en ? "Double-click for native scaling in every HUD group."
                                       : "Haz doble clic para usar la escala nativa en todos los grupos.");
        hud_preview_save_preset(en);
        const int original_scale = ui_scale_percent(g_settings.ui_scale);
        const uint32_t original_overrides = g_settings.hud_scale_disabled;
        ImGui::BeginDisabled(hud_preview_scale == original_scale && hud_preview_disabled == original_overrides);
        if (ImGui::Button(en ? "Revert" : "Revertir")) {
            hud_preview_scale = original_scale;
            hud_preview_disabled = original_overrides;
            if (hud_debug_started) hud_debug_refresh = true;
        }
        ImGui::EndDisabled();


        ImGui::SetCursorPosY(vp->Size.y - footer);
        ImGui::SetNextItemWidth(vp->Size.x * 0.46f);
        if (ImGui::SliderInt(en ? "HUD scale" : "Escala del HUD", &hud_preview_scale, UI_SCALE_MIN, 100, "%d%%") &&
            hud_debug_started)
            hud_debug_refresh = true;
        ImGui::SameLine();
        if (ImGui::Button(en ? "Apply" : "Aplicar")) {
            g_settings.ui_scale = hud_preview_scale;
            g_settings.hud_scale_disabled = hud_preview_disabled;
            settings_save();
            hud_preview_open = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(en ? "Cancel" : "Cancelar")) hud_preview_open = false;
    }
    ImGui::End();
}
