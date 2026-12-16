#pragma once

#include <array>
#include <type_traits>
#include <vector>
#include "../paths.h"
#include "imgui_internal.h"

// Matches tools/extract/pack_overlay_skin.py. All artwork is loaded from the local game export.
enum OverlayArt {
    FrameTop, FrameBottom, FrameLeft, FrameRight, FrameCenter,
    FrameTL, FrameBL, FrameTR, FrameBR, MenuIdle, Knob,
    ButtonLeft, ButtonRight, ButtonCenter, FocusLeft, FocusRight, FocusCenter,
    TrackLeft, TrackRight, TrackCenter, FillLeft, FillRight, FillCenter,
    Divider, SwordBanner, MenuSelected, KeyPlate, BackIcon, ToggleCircle, ToggleGreen,
    OptionsTitleShadow, OptionsTitleFace, OptionsTitleShadowEs, OptionsTitleFaceEs,
    HudTitleShadow, HudTitleFace, HudTitleShadowEs, HudTitleFaceEs, OverlayArtCount,
    PreviewMap = OverlayArtCount, PreviewMapRim, PreviewMoon, PreviewMarker, PreviewEnemyMarker,
    PreviewTalk, PreviewAutosave, PreviewChance, PreviewWarning, PreviewVision,
    PreviewEnemy, PreviewEffect, PreviewDebuff, PreviewDigit1, PreviewDigit2, PreviewDigit8, PreviewDigit0,
    PreviewCommandY, PreviewCommandA,
    PreviewL,
    PreviewR,
    PreviewZL,
    PreviewZR,
    PreviewDpad,
    PreviewSaveRim,
    PreviewSaveGlow,
    PreviewPromptDot,
    PreviewSpeechTail,
    PreviewSpeechNameLeft,
    PreviewSpeechNameRight,
    PreviewSpeechNameCenter,
    PreviewSpeechLeft,
    PreviewSpeechRight,
    PreviewSpeechTop,
    PreviewSpeechBottom,
    PreviewSpeechCenter,
    PreviewSpeechTL,
    PreviewSpeechBL,
    PreviewSpeechTR,
    PreviewSpeechBR,
    PreviewTimingDisk,
    PreviewTimingRing,
    PreviewTimingButton,
    PreviewWarningPlate,
    PreviewAttack,
    PreviewArtDisk,
    PreviewArtSelect,
    PreviewArtUp,
    PreviewArtDown,
    PreviewArtEye,
    PreviewArtSide,
    PreviewArtBack,
    PreviewArtTalent,
    PreviewArtHeal,
    PreviewArtBreak,
    PreviewArtThrust,
    PreviewLandmark,
    PreviewToast,
    PreviewNight,
    PreviewNightGlow,
    PreviewTarget,
    PreviewTargetDot,
    PreviewEnemyPin,
    PreviewEnemyDots,
    PreviewShulk,
    PreviewReyn,
    PreviewSharla,
    PreviewGauge, PreviewGaugeDisk, PreviewGaugeIcon,
    PreviewGaugeGlint,
    PreviewPartyEXP,
    PreviewPartyHP,
    PreviewPartyHPBack,
    PreviewPartyUp,
    PreviewPartyDown,
    PreviewPartyBarrier,
    PreviewPartyDefense,
    PreviewPartyAura,
    PreviewPartyPoison,
    PreviewAffinityRing,
    PreviewAffinityHeart, PreviewAffinityShulk, PreviewAffinitySharla,
    PreviewAggro,
    PreviewSpellRing,
    PreviewNpcTriangle,
    PreviewItemsPlate,
    PreviewWarningGlow,
    PreviewVisionRim,
    PreviewVisionBand,
    PreviewVisionAttack,
    PreviewVisionKO,
    PreviewVisionTimer,
    PreviewVisionTimerFill,
    PreviewVisionEnemy,
    PreviewVisionReyn,
    PreviewVisionTimerRim,
    PreviewArtCooldownBase,
    PreviewArtCooldownArc,
    PreviewArtRun,
    SaveHistoryArrow,
    SubtitleFaces,
    SubtitleCards = SubtitleFaces + 22,
    OverlayArtWithPreviewCount = SubtitleCards + 22
};

struct OverlaySprite {
    ImVec2 min, max;
    int width, height;
    int rect;
    std::vector<unsigned char> rgba;
};

static std::array<OverlaySprite, OverlayArtWithPreviewCount> overlay_art;
static ImFont *overlay_font;
static ImFont *overlay_mincho;
// Distinguishes sprite vertices from glyphs and solid-color widgets in the HDR pass.
static constexpr ImU32 overlay_sprite_rgb = IM_COL32(254,255,255,0);

// Live preview of settings that change the picture (menu_vk.cpp ui()): the widgets below report when they are
// hovered, focused or being changed inside such a zone, and the frame then fades the menu around that row.
static bool overlay_preview_zone;
static bool overlay_preview_hot;
static ImRect overlay_preview_row;
static float overlay_preview_label_y = -1.f;  // overlay_field_combo: where its label row starts

static void overlay_preview_track(float top, float bottom, bool hot) {
    if (!overlay_preview_zone || !hot || overlay_preview_hot) return;
    const ImRect work = ImGui::GetCurrentWindow()->WorkRect;
    overlay_preview_hot = true;
    overlay_preview_row = ImRect(work.Min.x, top, work.Max.x, bottom);
}

static bool overlay_preview_item_hot() {
    return ImGui::IsItemHovered() || ImGui::IsItemActive() || (ImGui::IsItemFocused() && GImGui->NavCursorVisible);
}

#include "overlay_romfs.h"

static std::vector<overlay_romfs::Record> overlay_load_pack() {
    char path[4096];
    FILE *file = fopen("overlay-skin.bin", "rb");
    if (!file && rt_resource("overlay-skin.bin", "overlay-skin.bin", path, sizeof path))
        file = fopen(path, "rb");
    if (!file) {
        const char *base = SDL_GetBasePath();
        if (base && snprintf(path, sizeof path, "%soverlay-skin.bin", base) < int(sizeof path))
            file = fopen(path, "rb");
    }
    if (!file) return {};
    using overlay_romfs::Record;
    unsigned char header[8];
    const auto word = [](const unsigned char *p) { return unsigned(p[0]) | (unsigned(p[1]) << 8); };
    const bool valid = fread(header, 1, sizeof header, file) == sizeof header &&
                       !memcmp(header, "XUI7", 4) && word(header + 4) == OverlayArtCount &&
                       word(header + 6) > 0 && word(header + 6) <= 256;
    const unsigned count = valid ? OverlayArtCount + word(header + 6) : 0;
    std::vector<Record> records;
    for (unsigned i = 0; i < count; ++i) {
        const bool glyph = i >= OverlayArtCount;
        const size_t size = glyph ? 10 : 4;
        if (fread(header, 1, 4, file) != 4) break;
        unsigned char tail[6];
        if (glyph && fread(tail, 1, size - 4, file) != size - 4) break;
        Record r{};
        r.code = glyph ? word(header) : 0;
        r.width = word(header + (glyph ? 2 : 0));
        r.height = glyph ? word(tail) : word(header + 2);
        r.top = glyph ? word(tail + 2) : 0;
        r.advance = glyph ? word(tail + 4) : 0;
        if (!r.width || !r.height || r.width > (glyph ? 512 : 1024) || r.height > (glyph ? 64 : 128) ||
            (glyph && (!r.code || r.top > 64 || !r.advance || r.advance > 64))) break;
        r.pixels.resize(r.width * r.height * (glyph ? 1 : 4));
        if (fread(r.pixels.data(), 1, r.pixels.size(), file) != r.pixels.size()) break;
        records.push_back(std::move(r));
    }
    fclose(file);
    if (!count || records.size() != count) return {};
    return records;
}

static std::vector<overlay_romfs::Record> overlay_preloaded;
static bool overlay_romfs_attempted;
static std::vector<overlay_romfs::Record> overlay_mincho_preloaded;
static std::vector<overlay_romfs::Record> overlay_preview_preloaded;

static void overlay_preload_romfs() {
    if (overlay_romfs_attempted) return;
    overlay_romfs_attempted = true;
    const uint64_t start = SDL_GetTicksNS();
    overlay_preloaded = overlay_romfs::load();
    overlay_preview_preloaded = overlay_romfs::load_preview_art();
    overlay_mincho_preloaded = overlay_romfs::load(true);
    rt_logf("[overlay-skin] RomFS decoded %zu records in %.2f ms\n",
            overlay_preloaded.size(), (SDL_GetTicksNS() - start) / 1e6);
}

static constexpr int knob_padding = 2;

// A game-font glyph at out_w x out_h pixels. With its distance field the edge is evaluated at the target size, with
// the coverage ramp kept about one target pixel wide, so the text stays sharp when the window is larger than the
// font's native cell; a local skin pack (masks only) falls back to filtering the mask.
static overlay_romfs::Bytes overlay_glyph_pixels(const overlay_romfs::Record &r, unsigned out_w, unsigned out_h) {
    using namespace overlay_romfs;
    if (r.field.empty() || !r.field_width || !r.field_height)
        return resize(r.pixels, r.width, r.height, out_w, out_h);
    Bytes out(size_t(out_w) * out_h);
    const float fx = float(r.width) / out_w, fy = float(r.height) / out_h;
    const float slope = glyph_slope / ImMax(fx, fy);  // (per target pixel: steeper when magnified)
    const int fw = r.field_width, fh = r.field_height;
    for (unsigned y = 0; y < out_h; ++y)
        for (unsigned x = 0; x < out_w; ++x) {
            const float sx = ImClamp(r.field_left + (x + .5f) * fx - .5f, 0.f, float(fw - 1));
            const float sy = ImClamp(r.field_top + (y + .5f) * fy - .5f, 0.f, float(fh - 1));
            const int l = int(sx), t = int(sy), rr = ImMin(l + 1, fw - 1), b = ImMin(t + 1, fh - 1);
            const float ax = sx - l, ay = sy - t;
            const auto at = [&](int px, int py) { return float(r.field[size_t(py) * fw + px]); };
            const float top = at(l, t) + (at(rr, t) - at(l, t)) * ax;
            const float bottom = at(l, b) + (at(rr, b) - at(l, b)) * ax;
            const float d = top + (bottom - top) * ay;
            out[size_t(y) * out_w + x] = uint8_t(ImClamp((d - glyph_edge) * slope, 0.f, 255.f) + .5f);
        }
    return out;
}

// merge_fallbacks runs right after each skin face is added, while it is still the atlas's last
// font, so MergeMode adds inside it join that face: codepoints the game font lacks (Cyrillic or CJK UI text)
// then render from the system/CJK fonts instead of '?'. Game glyphs are custom rects, registered after the TTF
// sources at atlas build, so they still win the lookup for overlapping codepoints.
template <typename MergeFallbacks>
static void overlay_load_skin(ImFontAtlas &atlas, float font_size, MergeFallbacks merge_fallbacks) {
    using overlay_romfs::Record;
    const uint64_t start = SDL_GetTicksNS();
    overlay_preload_romfs();
    auto records = overlay_preloaded;  // (copied: the atlas is rebuilt when the window's pixel scale changes)
    const bool native = !records.empty();
    if (!native) records = overlay_load_pack();
    if (records.empty()) return;
    const unsigned base_count = records.size();
    records.insert(records.end(), overlay_preview_preloaded.begin(), overlay_preview_preloaded.end());
    const unsigned mincho_start = records.size();
    records.insert(records.end(), overlay_mincho_preloaded.begin(), overlay_mincho_preloaded.end());
    const unsigned count = records.size();
    // Give bilinear filtering transparent texels around the original knob.
    Record &knob = records[Knob];
    const unsigned knob_width = knob.width, knob_height = knob.height;
    const auto knob_pixels = std::move(knob.pixels);
    knob.width += 2 * knob_padding;
    knob.height += 2 * knob_padding;
    knob.pixels.resize(4 * knob.width * knob.height);
    for (int y = 0; y < knob.height; ++y) {
        const int source_y = ImClamp(y - knob_padding, 0, int(knob_height) - 1);
        for (int x = 0; x < knob.width; ++x) {
            const int source_x = ImClamp(x - knob_padding, 0, int(knob_width) - 1);
            auto *dst = &knob.pixels[4 * (y * knob.width + x)];
            memcpy(dst, &knob_pixels[4 * (source_y * knob_width + source_x)], 4);
            if (source_x != x - knob_padding || source_y != y - knob_padding)
                dst[3] = 0;
        }
    }


    ImFontConfig cfg;
    cfg.SizePixels = font_size;
    static const ImWchar seed_range[] = {0xFFFD, 0xFFFD, 0};
    cfg.GlyphRanges = seed_range;
    ImFont *font = atlas.AddFontDefault(&cfg);
    merge_fallbacks();
    ImFont *mincho = mincho_start < count ? atlas.AddFontDefault(&cfg) : nullptr;
    if (mincho) merge_fallbacks();
    std::vector<int> rects;
    const float scale = font_size / 30.f;
    for (unsigned i = 0; i < count; ++i) {
        Record &r = records[i];
        if (!r.width || !r.height) {
            rects.push_back(-1);
        } else if (!r.code) {
            rects.push_back(atlas.AddCustomRectRegular(r.width, r.height));
        } else {
            const unsigned out_w = ImMax(1u, unsigned(lroundf(r.width * scale)));
            const unsigned out_h = ImMax(1u, unsigned(lroundf(r.height * scale)));
            r.pixels = overlay_glyph_pixels(r, out_w, out_h);
            r.width = out_w;
            r.height = out_h;
            ImFont *face = i < mincho_start ? font : mincho;
            rects.push_back(atlas.AddCustomRectFontGlyph(face, ImWchar(r.code),
                r.width, r.height, r.advance * scale, ImVec2(0, (float(r.top) - 7) * scale)));
        }
    }
    if (!atlas.Build()) return;
    unsigned char *pixels;
    int width, height;
    atlas.GetTexDataAsRGBA32(&pixels, &width, &height);
    for (unsigned i = 0; i < count; ++i) {
        Record &r = records[i];
        if (rects[i] < 0) continue;
        const ImFontAtlasCustomRect *rect = atlas.GetCustomRectByIndex(rects[i]);
        if (!rect->IsPacked()) return;
        for (unsigned y = 0; y < r.height; ++y) {
            auto *dst = pixels + 4 * ((rect->Y + y) * width + rect->X);
            if (!r.code) {
                memcpy(dst, r.pixels.data() + 4 * y * r.width, 4 * r.width);
            } else {
                for (unsigned x = 0; x < r.width; ++x) {
                    dst[x * 4] = dst[x * 4 + 1] = dst[x * 4 + 2] = 255;
                    dst[x * 4 + 3] = r.pixels[y * r.width + x];
                }
            }
        }
        if (!r.code) {
            OverlaySprite &sprite = overlay_art[i < base_count ? i : OverlayArtCount + i - base_count];
            sprite.width = r.width;
            sprite.height = r.height;
            sprite.rect = rects[i];
            sprite.rgba = std::move(r.pixels);
            atlas.CalcCustomRectUV(rect, &sprite.min, &sprite.max);
            // Linear filtering at rectangle boundaries otherwise samples the atlas gutter.
            sprite.min.x += .5f / width;
            sprite.min.y += .5f / height;
            sprite.max.x -= .5f / width;
            sprite.max.y -= .5f / height;
        } else {
            ImFont *face = i < mincho_start ? font : mincho;
            const int index = face->IndexLookup[r.code];
            if (index >= face->Glyphs.Size) continue;
            ImFontGlyph &glyph = face->Glyphs[index];
            glyph.X1 = glyph.X0 + r.width;
            glyph.Y1 = glyph.Y0 + r.height;
        }
    }
    atlas.TexPixelsUseColors = true;
    overlay_font = font;
    overlay_mincho = mincho;
    rt_logf("[overlay-skin] %s loaded in %.2f ms (%u records)\n",
            native ? "RomFS" : "local pack", (SDL_GetTicksNS() - start) / 1e6, count);
}

static void overlay_image(ImDrawList *draw, OverlayArt art, float x, float y, float w, float h,
                          ImU32 tint = IM_COL32_WHITE) {
    if (w <= 0 || h <= 0) return;
    const OverlaySprite &s = overlay_art[art];
    if (art == Knob) {
        // UVs start and end at texel centers, so each side spans padding minus half a texel.
        const float dx = w * (knob_padding - .5f) / (s.width - 2 * knob_padding);
        const float dy = h * (knob_padding - .5f) / (s.height - 2 * knob_padding);
        x -= dx;
        y -= dy;
        w += 2 * dx;
        h += 2 * dy;
    }
    draw->AddImage(ImGui::GetIO().Fonts->TexID, ImVec2(x, y), ImVec2(x + w, y + h), s.min, s.max, (tint & IM_COL32_A_MASK) | overlay_sprite_rgb);
}

static void overlay_panel(ImDrawList *draw, ImVec2 p, ImVec2 size, bool fill = true) {
    const float k = ImMin(24.f * ImGui::GetFontSize() / 20.f, ImMin(size.x, size.y) * .5f);
    const float x = p.x, y = p.y, w = size.x, h = size.y;
    if (fill) overlay_image(draw, FrameCenter, x+k, y+k, w-2*k, h-2*k);
    overlay_image(draw, FrameTop, x+k, y, w-2*k, k);
    overlay_image(draw, FrameBottom, x+k, y+h-k, w-2*k, k);
    overlay_image(draw, FrameLeft, x, y+k, k, h-2*k);
    overlay_image(draw, FrameRight, x+w-k, y+k, k, h-2*k);
    overlay_image(draw, FrameTL, x, y, k, k);
    overlay_image(draw, FrameBL, x, y+h-k, k, k);
    overlay_image(draw, FrameTR, x+w-k, y, k, k);
    overlay_image(draw, FrameBR, x+w-k, y+h-k, k, k);
}

static void overlay_strip(ImDrawList *draw, OverlayArt left, ImVec2 p, ImVec2 size, ImU32 tint = IM_COL32_WHITE) {
    const OverlaySprite &s = overlay_art[left];
    const float cap = ImMin(size.x * .5f, size.y * s.width / s.height);
    overlay_image(draw, left, p.x, p.y, cap, size.y, tint);
    overlay_image(draw, OverlayArt(left+2), p.x+cap, p.y, size.x-2*cap, size.y, tint);
    overlay_image(draw, OverlayArt(left+1), p.x+size.x-cap, p.y, cap, size.y, tint);
}

static float overlay_key_width(const char *label) {
    return ImGui::CalcTextSize(label).x + ImGui::GetFontSize();
}

static void overlay_key(const char *label) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    const float size = ImGui::GetFontSize();
    const float width = overlay_key_width(label);
    ImDrawList *draw = ImGui::GetWindowDrawList();
    overlay_image(draw, KeyPlate, p.x, p.y+(h-size)*.5f, width, size);
    draw->AddText(ImVec2(p.x+size*.5f,p.y+(h-size)*.5f), IM_COL32(52,45,39,255), label);
    ImGui::Dummy(ImVec2(width,h));
}

static void overlay_title(OverlayArt shadow) {
    const ImVec2 p = ImGui::GetWindowPos();
    const OverlaySprite &banner = overlay_art[SwordBanner];
    const float aspect = float(banner.width) / banner.height;
    const float width = ImMin(ImGui::GetWindowWidth(), ImGui::GetFrameHeight() * 1.68f * aspect);
    const float height = width / aspect;
    const float scale = height / 161.f;
    const float text_x = p.x + 170.f * scale;
    const OverlaySprite &label = overlay_art[shadow];
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->PushClipRectFullScreen();
    overlay_image(draw, SwordBanner, p.x, p.y, width, height);
    overlay_image(draw, shadow, text_x, p.y, label.width * scale, label.height * scale);
    overlay_image(draw, OverlayArt(shadow + 1), text_x, p.y, label.width * scale, label.height * scale);
    draw->PopClipRect();
    ImGui::Dummy(ImVec2(0.f, ImMax(1.f, height - ImGui::GetCursorPosY())));
}

static void overlay_menu_bar(ImDrawList *draw, ImVec2 p, ImVec2 size, const char *label, bool selected) {
    const OverlaySprite &sprite = overlay_art[selected ? MenuSelected : MenuIdle];
    // The exported tabs have two faint edge texels before the solid fill.
    ImVec2 uv = sprite.min;
    uv.x += 2.f * (sprite.max.x - sprite.min.x) / (sprite.width - 1);
    draw->AddImage(ImGui::GetIO().Fonts->TexID, p, ImVec2(p.x + size.x, p.y + size.y),
                   uv, sprite.max, IM_COL32_A_MASK | overlay_sprite_rgb);
    const float inset = ImMin(size.y*.80f, size.x*.2f);
    const float text_width = ImGui::CalcTextSize(label, nullptr, true).x;
    const float font_size = ImGui::GetFontSize() * ImMin(1.f, (size.x - inset * 2) / ImMax(1.f, text_width));
    // Both menu sprites have visible artwork at rows 3 through 38 of the 48-row slice.
    const float text_y = p.y + size.y * (21.f / 48.f) - font_size * .5f;
    draw->PushClipRect(ImVec2(p.x+inset-2.f,p.y), ImVec2(p.x+size.x-inset,p.y+size.y), true);
    draw->AddText(ImGui::GetFont(), font_size, ImVec2(p.x+inset,text_y),
                  selected ? IM_COL32(38,45,24,255) : IM_COL32(246,241,231,255),
                  label, ImGui::FindRenderedTextEnd(label));
    draw->PopClipRect();
}

enum class OverlayButton { Action, Menu, SelectedMenu };

static bool overlay_button(const char *label, ImVec2 size = {}, OverlayButton kind = OverlayButton::Action) {
    if (!overlay_font) return ImGui::Button(label, size);
    const ImVec2 text = ImGui::CalcTextSize(label, nullptr, true);
    if (size.x == 0) size.x = text.x + ImGui::GetStyle().FramePadding.x * 2;
    if (size.y == 0) size.y = ImGui::GetFrameHeight();
    ImGui::PushStyleColor(ImGuiCol_Text, 0u);
    ImGui::PushStyleColor(ImGuiCol_Button, 0u);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, 0u);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, 0u);
    if (kind == OverlayButton::Action) ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(kind == OverlayButton::Action ? 5 : 4);
    const ImVec2 p = ImGui::GetItemRectMin();
    size = ImGui::GetItemRectSize();
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const bool enabled = !(GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled);
    if (kind != OverlayButton::Action) {
        overlay_menu_bar(draw, p, size, label, kind == OverlayButton::SelectedMenu);
        return pressed;
    }
    overlay_strip(draw, ImGui::IsItemHovered() || ImGui::IsItemFocused() ? FocusLeft : ButtonLeft,
                  ImVec2(p.x,p.y+size.y*.025f), size, enabled ? IM_COL32_WHITE : IM_COL32(255,255,255,105));
    const float gap = ImMin(9.f, size.x * .15f);
    const float fit = ImMin(1.f, (size.x - gap * 2) / ImMax(1.f, text.x));
    draw->PushClipRect(p, ImGui::GetItemRectMax(), true);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize()*fit,
                  ImVec2(p.x+(size.x-text.x*fit)*.5f,p.y+(size.y-text.y*fit)*.5f),
                  IM_COL32(52,45,39,enabled ? 255 : 170), label, ImGui::FindRenderedTextEnd(label));
    draw->PopClipRect();
    return pressed;
}

template<typename T>
static bool overlay_slider(const char *label, T *value, T min, T max, const char *format = nullptr, ImGuiSliderFlags flags = 0) {
    constexpr ImGuiDataType type = std::is_same_v<T, int> ? ImGuiDataType_S32 : ImGuiDataType_Float;
    if (!overlay_font) return ImGui::SliderScalar(label, type, value, &min, &max, format, flags);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float width = ImGui::CalcItemWidth(), height = ImGui::GetFrameHeight();
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, 0u);
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, 0u);
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, 0u);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
    const ImU32 text_color = ImGui::GetColorU32(ImGuiCol_Text);
    const ImGuiID id = ImGui::GetID(label);
    // Keep ImGui's own text rendering while the slider is in direct-entry mode.
    const bool custom_text = !ImGui::TempInputIsActive(id) &&
        !(ImGui::GetIO().KeyCtrl && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) &&
        !(GImGui->NavActivateId == id && (GImGui->NavActivateFlags & ImGuiActivateFlags_PreferInput));
    if (custom_text) ImGui::PushStyleColor(ImGuiCol_Text, 0u);
    const bool changed = ImGui::SliderScalar(label, type, value, &min, &max, format, flags);
    ImGui::PopStyleColor(custom_text ? 7 : 6);
    overlay_preview_track(p.y - ImGui::GetFontSize() * .5f, ImGui::GetItemRectMax().y, overlay_preview_item_hot());
    if (ImGui::IsItemVisible() && !ImGui::TempInputIsActive(ImGui::GetItemID())) {
        const float fraction = ImSaturate(float(*value-min) / (max-min));
        const float inset = 2.f + ImGui::GetStyle().GrabMinSize * .5f;
        const float x = p.x + inset, w = ImMax(1.f, width - inset * 2);
        const float y = p.y + height * .77f;
        ImDrawList *draw = ImGui::GetWindowDrawList();
        if (custom_text) {
            char display[64];
            ImGui::DataTypeFormatString(display, sizeof display, type, value, format);
            const float text_width = ImGui::CalcTextSize(display).x;
            draw->AddText(ImVec2(p.x+(width-text_width)*.5f,y - ImGui::GetFontSize() - 6.f),
                          text_color, display);
            draw->AddText(ImVec2(p.x+width+ImGui::GetStyle().ItemInnerSpacing.x,
                                 p.y+ImGui::GetStyle().FramePadding.y),
                          text_color, label, ImGui::FindRenderedTextEnd(label));
        }
        const ImU32 tint = ImGui::GetColorU32(IM_COL32_WHITE);
        overlay_strip(draw, TrackLeft, ImVec2(x,y-2), ImVec2(w,4), tint);
        if (fraction > 0) overlay_strip(draw, FillLeft, ImVec2(x,y-2), ImVec2(w*fraction,4), tint);
        if (ImGui::IsItemFocused() || ImGui::IsItemActive())
            overlay_strip(draw, FocusLeft, ImVec2(x+w*fraction-7, y-14*.475f), ImVec2(14,14), tint);
        else
            overlay_image(draw, Knob, x+w*fraction-6, y-6, 12, 12, tint);
    }
    return changed;
}

static void overlay_outline(ImDrawList *draw, ImVec2 low, ImVec2 high) {
    if (!overlay_font) {
        draw->AddRect(low, high, IM_COL32(105,207,255,220));
        return;
    }
    const float w = high.x-low.x, h = high.y-low.y;
    const float k = ImMin(12.f, ImMin(w,h)*.5f);
    overlay_image(draw, FrameTL, low.x, low.y, k, k);
    overlay_image(draw, FrameTR, high.x-k, low.y, k, k);
    overlay_image(draw, FrameBL, low.x, high.y-k, k, k);
    overlay_image(draw, FrameBR, high.x-k, high.y-k, k, k);
}


static bool overlay_begin_combo(const char *label, const char *preview) {
    if (!overlay_font) return ImGui::BeginCombo(label, preview);
    ImGuiWindow *window = ImGui::GetCurrentWindow();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight(), w = ImGui::CalcItemWidth();
    const ImGuiID id = window->GetID(label);
    const ImGuiID popup = ImHashStr("##ComboPopup", 0, id);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, 0u);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
    const bool opened = ImGui::BeginCombo(label, nullptr, ImGuiComboFlags_NoArrowButton);
    ImGui::PopStyleColor(3);
    {
        const float top = overlay_preview_label_y >= 0.f ? ImMin(overlay_preview_label_y, p.y) : p.y;
        overlay_preview_label_y = -1.f;
        const bool hot = opened || GImGui->HoveredId == id || ImGui::IsPopupOpen(popup, ImGuiPopupFlags_AnyPopupLevel) ||
                         (GImGui->NavId == id && GImGui->NavCursorVisible);
        if (hot && overlay_preview_zone && !overlay_preview_hot) {
            const ImRect work = window->WorkRect;  // (the popup may be the current window by now)
            overlay_preview_hot = true;
            overlay_preview_row = ImRect(work.Min.x, top, work.Max.x, p.y + h);
        }
    }
    if (!window->SkipItems && window->ClipRect.Overlaps(ImRect(p,ImVec2(p.x+w,p.y+h)))) {
        const bool highlighted = opened || ImGui::IsPopupOpen(popup, ImGuiPopupFlags_AnyPopupLevel) ||
            GImGui->NavId == id || GImGui->HoveredId == id;
        ImDrawList *draw = window->DrawList;
        overlay_strip(draw, highlighted ? FocusLeft : ButtonLeft, ImVec2(p.x,p.y+h*.025f), ImVec2(w,h));
        const float inset = ImMin(17.f,w*.17f);
        const float arrow_width = ImMin(h*.68f,w*.24f);
        const ImU32 ink = IM_COL32(52,45,39,255);
        const float font = ImGui::GetFontSize();
        if (preview) {
            const float fit = ImClamp((w-inset-arrow_width-4) / ImMax(1.f,ImGui::CalcTextSize(preview).x), .75f, 1.f);
            draw->PushClipRect(ImVec2(p.x+inset-2.f,p.y), ImVec2(p.x+w-arrow_width,p.y+h), true);
            draw->AddText(ImGui::GetFont(), font*fit, ImVec2(p.x+inset,p.y+(h-font*fit)*.5f), ink, preview);
            draw->PopClipRect();
        }
        ImGui::RenderArrow(draw, ImVec2(p.x+w-arrow_width,p.y+(h-font*.72f)*.5f), ink, ImGuiDir_Down, .72f);
    }
    return opened;
}

static float overlay_back_prompt_width(const char *label, bool gamepad) {
    const float icon = gamepad ? ImGui::GetFontSize() * 1.45f : overlay_key_width("Esc");
    return icon + 4.f + ImGui::CalcTextSize(label).x;
}

static void overlay_back_prompt(const char *label, bool gamepad) {
    const float height = ImGui::GetFrameHeight();
    if (gamepad) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float icon = ImGui::GetFontSize() * 1.45f;
        overlay_image(ImGui::GetWindowDrawList(), BackIcon, p.x, p.y+(height-icon)*.5f, icon, icon);
        ImGui::Dummy(ImVec2(icon, height));
    } else {
        overlay_key("Esc");
    }
    ImGui::SameLine(0.f, 4.f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
}

static bool overlay_checkbox(const char *label, bool *value) {
    if (!overlay_font) return ImGui::Checkbox(label, value);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, 0u);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, 0u);
    ImGui::PushStyleColor(ImGuiCol_CheckMark, 0u);
    const bool changed = ImGui::Checkbox(label, value);
    ImGui::PopStyleColor(4);
    overlay_preview_track(p.y, ImGui::GetItemRectMax().y, overlay_preview_item_hot());
    if (ImGui::IsItemVisible()) {
        const float h = ImGui::GetFrameHeight();
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const float diameter = h * .82f;
        const ImVec2 center(p.x+h*.5f,p.y+h*.5f);
        overlay_image(draw, *value ? ToggleGreen : ToggleCircle,
                      center.x-diameter*.5f, center.y-diameter*.5f, diameter, diameter);
        const float ring = diameter * .68f;
        if (*value) overlay_image(draw, Knob, center.x-ring*.5f, center.y-ring*.5f, ring, ring);
    }
    return changed;
}

static void overlay_selection_label(const char *label) {
    if (!overlay_font) { ImGui::TextWrapped("%s", label); return; }
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    const float width = ImGui::GetContentRegionAvail().x;
    overlay_menu_bar(ImGui::GetWindowDrawList(), p, ImVec2(width,h), label, true);
    ImGui::Dummy(ImVec2(width,h));
}
