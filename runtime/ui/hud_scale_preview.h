#pragma once

// The render thread records the same rectangles it uses to classify HUD draws.
struct HudPreviewHit {
    float box[4];
    HudScaleGroup group;
};

static bool hud_preview_open;
static float hud_preview_scale;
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
extern "C" float menu_hud_preview_scale(void) { return hud_preview_scale; }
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
        if (hud_debug_started) hud_preview_open = false;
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

static const char *const hud_preview_names[][2] = {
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
static_assert(IM_ARRAYSIZE(hud_preview_names) == HUD_SCALE_GROUP_COUNT);

static void hud_preview_pick(bool en, float top, float bottom, bool over_controls = false) {
    if (!hud_visible || hud_present_frame != hud_hit_frame || !hud_hit_count ||
        hud_crop[2] <= 0 || hud_crop[3] <= 0 || hud_view[2] <= 0 || hud_view[3] <= 0) {
        hud_selecting = false;
        return;
    }
    const ImGuiIO &io = ImGui::GetIO();
    const ImVec2 mouse = io.MousePos;
    const ImVec2 scene_min(hud_view[0], fmaxf(hud_view[1], top));
    const ImVec2 scene_max(hud_view[0] + hud_view[2], fminf(hud_view[1] + hud_view[3], bottom));
    const bool inside = !over_controls && mouse.x >= scene_min.x && mouse.x <= scene_max.x &&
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
            overlay_outline(draw, lo, hi);
        if (!inside || mouse.x < lo.x || mouse.x > hi.x || mouse.y < lo.y || mouse.y > hi.y)
            continue;
        const float area = (hit.box[2] - hit.box[0]) * (hit.box[3] - hit.box[1]);
        if (area <= best_area) {
            best = &hit;
            best_area = area;
        }
    }
    if (marquee) {
        if (!overlay_font) draw->AddRectFilled(drag_min, drag_max, IM_COL32(105,207,255,35));
        overlay_outline(draw, drag_min, drag_max);
    }
    if (released) {
        const uint32_t selected = marquee ? covered : best ? 1u << best->group : 0;
        hud_selected = hud_select_add ? hud_selected | selected : selected;
        hud_selecting = false;
    }
    if (!best || marquee) return;

    const bool scaled = hud_scale_group_enabled(hud_preview_disabled, best->group);
    ImGui::SetTooltip("%s\n%s", hud_preview_names[best->group][!en],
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

static void hud_preview_preset_picker(bool en, float width, bool focus) {
    ImGui::SetNextItemWidth(width);
    const bool opened = overlay_begin_combo("##hud_presets", en ? "Load preset" : "Cargar preajuste");
    if (focus && !opened) {
        ImGuiWindow *controls = ImGui::GetCurrentWindow();
        ImGui::FocusWindow(controls);
        ImGui::SetFocusID(ImGui::GetItemID(), controls);
        ImGui::SetNavCursorVisibleAfterMove();
    }
    if (opened) {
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

static ImGuiLastItemData hud_preview_save_preset(bool en) {
    if (overlay_button(en ? "Save preset" : "Guardar preajuste")) {
        hud_preset_name[0] = 0;
        hud_preset_save_failed = false;
        ImGui::OpenPopup("##save_hud_preset");
    }
    const ImGuiLastItemData save_item = GImGui->LastItemData;
    if (!ImGui::BeginPopupModal("##save_hud_preset", nullptr, ImGuiWindowFlags_AlwaysAutoResize |
                              ImGuiWindowFlags_NoTitleBar))
        return save_item;
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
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
    if (overlay_button(replacing ? (en ? "Replace preset" : "Reemplazar preajuste") :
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
    if (overlay_button(en ? "Cancel" : "Cancelar")) ImGui::CloseCurrentPopup();
    if (hud_preset_save_failed)
        ImGui::TextUnformatted(en ? "Could not save preset." : "No se pudo guardar el preajuste.");
    ImGui::EndPopup();
    return save_item;
}

static void hud_preview_render() {
    const bool en = g_settings.ui_lang == 1;
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("##hud_scale_preview", nullptr, flags)) {
        const bool skinned = overlay_font != nullptr;
        const ImGuiStyle &style = ImGui::GetStyle();
        const float row = ImGui::GetFrameHeightWithSpacing();
        const float footer_height = skinned ? 84.f : row;
        const float footer = footer_height + style.WindowPadding.y;
        const char *title = en ? "HUD Scaling" : "Escala del HUD";
        const char *save = en ? "Save debug frame" : "Guardar fotograma de depuración";
        const char *instructions = en ? "Click or drag on the scene to select HUD elements."
                                      : "Pulsa o arrastra sobre la escena para seleccionar elementos del HUD.";
        const char *key = en ? "Space" : "Espacio";
        const char *hint = en ? "Advance gameplay" : "Avanzar la partida";
        const float controls_width = ImGui::CalcTextSize(key).x + ImGui::GetFontSize() +
            ImGui::CalcTextSize(hint).x + ImGui::CalcTextSize(save).x +
            2 * style.FramePadding.x + 3 * style.ItemSpacing.x;
        const float inset = skinned ? style.FramePadding.x * 2 : 0.f;
        const bool stacked_debug = hud_debug_started && ImGui::GetContentRegionAvail().x <
            ImGui::CalcTextSize(instructions).x + controls_width + inset * 2;
        if (skinned) overlay_title(en ? HudTitleShadow : HudTitleShadowEs);
        else ImGui::TextUnformatted(title);

        const ImVec2 header = ImGui::GetCursorScreenPos();
        const float content_height = ImGui::GetFrameHeight() + (stacked_debug ? row : 0);
        const float header_height = content_height + (skinned ? 44.f : 0.f);
        if (skinned) {
            overlay_panel(ImGui::GetWindowDrawList(), header, ImVec2(ImGui::GetContentRegionAvail().x, header_height));
            ImGui::Indent(inset);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (header_height-content_height)*.5f);
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextWrapped("%s", instructions);
        ImGuiContext &nav = *GImGui;
        ImGuiWindow *preview = ImGui::GetCurrentWindow();
        const bool gamepad_move = nav.NavMoveSubmitted && nav.NavInputSource == ImGuiInputSource_Gamepad;
        const char *cancel = en ? "Cancel" : "Cancelar";
        const char *apply = en ? "Apply" : "Aplicar";
        const bool from_footer = gamepad_move && nav.NavWindow == preview && nav.NavMoveDir == ImGuiDir_Up &&
                                 (nav.NavId == ImGui::GetID("##hud_scale") ||
                                  nav.NavId == ImGui::GetID(cancel) || nav.NavId == ImGui::GetID(apply));
        if (from_footer) ImGui::NavMoveRequestCancel();
        ImGuiLastItemData header_action{};
        bool focus_preset = false;
        if (hud_debug_started) {
            if (!stacked_debug)
                ImGui::SameLine(vp->Size.x - style.WindowPadding.x - inset - controls_width);
            if (skinned) {
                overlay_key(key);
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(hint);
            } else {
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%s: %s", key, hint);
            }
            ImGui::SameLine();
            if (overlay_button(save)) hud_debug_capture = true;
            header_action = nav.LastItemData;
            focus_preset = gamepad_move && ImGui::IsItemFocused() && nav.NavMoveDir == ImGuiDir_Down;
            if (focus_preset) ImGui::NavMoveRequestCancel();
        }
        if (skinned) ImGui::Unindent(style.FramePadding.x * 2);
        const float top = ImMax(ImGui::GetCursorScreenPos().y, header.y + header_height);
        ImGui::SetCursorPosY(ImMax(ImGui::GetCursorPosY(), vp->Size.y * .28f));
        const ImVec2 panel = ImGui::GetCursorScreenPos();
        const ImVec2 panel_size(ImMin(ImGui::GetContentRegionAvail().x, OVERLAY_RAIL_WIDTH),
            ImMax(1.f, ImMin(row * 9 + 2 * style.WindowPadding.y, vp->Pos.y + vp->Size.y - footer - row - panel.y)));
        if (skinned)
            overlay_panel(ImGui::GetWindowDrawList(), panel, panel_size);
        const ImVec4 widget_cursor = ImGui::GetStyleColorVec4(ImGuiCol_NavCursor);
        if (skinned) ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
        if (focus_preset) ImGui::SetNextWindowScroll(ImVec2(0, 0));
        ImGui::BeginChild("hud_controls", panel_size, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
        if (skinned) ImGui::PushStyleColor(ImGuiCol_NavCursor, widget_cursor);
        hud_preview_preset_picker(en, ImGui::GetContentRegionAvail().x, focus_preset);
        if (hud_selected) {
            const char *selection = nullptr;
            for (unsigned i = 0; i < HUD_SCALE_GROUP_COUNT; ++i) {
                if (hud_selected == (1u << i)) selection = hud_preview_names[i][!en];
            }
            overlay_selection_label(selection ? selection : en ? "Multiple elements" : "Varios elementos");
        }
        const char *custom = en ? "Custom scaling" : "Escala personalizada";
        const char *native = en ? "Native scaling" : "Escala nativa";
        const char *all = en ? "Scale everything" : "Escalar todo";
        const char *none = en ? "Scale nothing" : "No escalar nada";
        const float pair_width = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * .5f;
        const float longest = ImMax(ImMax(ImGui::CalcTextSize(custom).x, ImGui::CalcTextSize(native).x),
                                    ImMax(ImGui::CalcTextSize(all).x, ImGui::CalcTextSize(none).x));
        const bool paired = skinned && pair_width >= longest + 12.f;
        const ImVec2 button_size(paired ? pair_width : ImGui::GetContentRegionAvail().x, 0);
        ImGui::BeginDisabled(!hud_selected);
        if (overlay_button(custom, button_size)) hud_preview_set_scale(hud_selected, true);
        if (paired) ImGui::SameLine();
        if (overlay_button(native, button_size)) hud_preview_set_scale(hud_selected, false);
        ImGui::EndDisabled();
        overlay_button(all, button_size);
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            hud_preview_set_scale(HUD_SCALE_DISABLED_MASK, true);
        ImGui::SetItemTooltip("%s", en ? "Double-click to scale every HUD group."
                                       : "Haz doble clic para escalar todos los grupos del HUD.");
        if (paired) ImGui::SameLine();
        overlay_button(none, button_size);
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            hud_preview_set_scale(HUD_SCALE_DISABLED_MASK, false);
        ImGui::SetItemTooltip("%s", en ? "Double-click for native scaling in every HUD group."
                                       : "Haz doble clic para usar la escala nativa en todos los grupos.");
        ImGuiLastItemData last_control = hud_preview_save_preset(en);
        const int original_scale = ui_scale_percent(g_settings.ui_scale);
        const uint32_t original_overrides = g_settings.hud_scale_disabled;
        const bool can_revert = hud_preview_scale != original_scale || hud_preview_disabled != original_overrides;
        ImGui::BeginDisabled(!can_revert);
        if (overlay_button(en ? "Revert" : "Revertir")) {
            hud_preview_scale = original_scale;
            hud_preview_disabled = original_overrides;
            if (hud_debug_started) hud_debug_refresh = true;
        }
        if (can_revert) last_control = nav.LastItemData;
        ImGui::EndDisabled();

        ImGuiWindow *controls = ImGui::GetCurrentWindow();
        const bool at_boundary = gamepad_move && nav.NavMoveSubmitted && nav.NavWindow == controls &&
                                 nav.NavMoveResultLocal.ID == 0 && nav.NavMoveResultOther.ID == 0;
        const bool to_slider = at_boundary && nav.NavMoveDir == ImGuiDir_Down;
        const bool to_header = at_boundary && header_action.ID && nav.NavMoveDir == ImGuiDir_Up;
        if (to_slider || to_header) ImGui::NavMoveRequestCancel();
        if (from_footer) {
            ImGui::FocusWindow(controls);
            ImGui::SetNavID(last_control.ID, ImGuiNavLayer_Main, controls->NavRootFocusScopeId,
                            ImGui::WindowRectAbsToRel(controls, last_control.NavRect));
            ImGui::SetNavCursorVisibleAfterMove();
            ImGui::ScrollToRect(controls, last_control.NavRect);
        }
        if (skinned) ImGui::PopStyleColor();
        ImGui::EndChild();
        if (skinned) ImGui::PopStyleColor();
        if (to_header) {
            ImGui::FocusWindow(preview);
            ImGui::SetNavID(header_action.ID, ImGuiNavLayer_Main, preview->NavRootFocusScopeId,
                            ImGui::WindowRectAbsToRel(preview, header_action.NavRect));
            ImGui::SetNavCursorVisibleAfterMove();
        }

        const float bottom = vp->Pos.y + vp->Size.y - footer;
        const bool over_controls = ImGui::IsMouseHoveringRect(panel,
            ImVec2(panel.x + panel_size.x, panel.y + panel_size.y), false);
        if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) hud_selecting = false;
        else hud_preview_pick(en, top, bottom, over_controls);

        ImGui::SetCursorPosY(vp->Size.y - footer);
        if (skinned) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            overlay_panel(ImGui::GetWindowDrawList(), p, ImVec2(ImGui::GetContentRegionAvail().x, footer_height));
            ImGui::SetCursorScreenPos(ImVec2(p.x+style.FramePadding.x*2.f,
                                           p.y+(footer_height-ImGui::GetFrameHeight())*.5f));
        }
        const char *scale_label = en ? "HUD scale" : "Escala del HUD";
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(scale_label);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImMin(290.f, ImGui::GetContentRegionAvail().x * .5f));
        if (overlay_slider("##hud_scale", &hud_preview_scale, float(UI_SCALE_MIN), 100.f, "%.0f%%", ImGuiSliderFlags_NoRoundToFormat)
            && hud_debug_started)
            hud_debug_refresh = true;
        if (to_slider) {
            ImGui::FocusWindow(preview);
            ImGui::SetFocusID(ImGui::GetItemID(), preview);
            ImGui::SetNavCursorVisibleAfterMove();
        }
        const float actions = ImGui::CalcTextSize(cancel).x + ImGui::CalcTextSize(apply).x +
            style.FramePadding.x * 6 + style.ItemSpacing.x + style.WindowPadding.x;
        if (skinned) {
            const char *back = en ? "Back" : "Atrás";
            const bool gamepad = input_using_gamepad();
            const float width = overlay_back_prompt_width(back, gamepad);
            ImGui::SameLine(vp->Size.x - actions - width - 24.f);
            overlay_back_prompt(back, gamepad);
        }
        ImGui::SameLine(vp->Size.x - actions);
        if (overlay_button(cancel)) hud_preview_open = false;
        ImGui::SameLine();
        if (overlay_button(apply)) {
            g_settings.ui_scale = lroundf(hud_preview_scale);
            g_settings.hud_scale_disabled = hud_preview_disabled;
            settings_save();
            hud_preview_open = false;
        }
    }
    ImGui::End();
}
