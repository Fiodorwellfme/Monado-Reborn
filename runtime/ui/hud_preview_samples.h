#pragma once

// Reference rectangles use the game's 1280×720 design viewport.
enum class HudSampleAnchor { Element, TopLeft, TopRight, TopCenter, RightCenter, BottomLeft, BottomCenter, BottomRight };

struct HudPreviewSample {
    HudScaleGroup group;
    const char *label;
    const char *spanish;
    const char *example;
    OverlayArt art;
    ImVec2 center;
    ImVec2 size;
    HudSampleAnchor anchor = HudSampleAnchor::Element;
};

static const HudPreviewSample exploration_samples[] = {
    {HUD_SCALE_MAP, "Minimap", "Minimapa", "", PreviewMap, {1191, 90}, {176, 176}, HudSampleAnchor::TopRight},
    {HUD_SCALE_MAP, "Time / icon", "Hora / icono", "3:42", PreviewMoon, {1193, 184}, {88, 30}, HudSampleAnchor::TopRight},
    {HUD_SCALE_MAP, "Location", "Lugar", "Commercial District", OverlayArtWithPreviewCount, {1228, 211}, {270, 24}, HudSampleAnchor::TopRight},
    {HUD_SCALE_COMMANDS, "Commands", "Controles", "", PreviewL, {1194, 236}, {164, 15}, HudSampleAnchor::TopRight},
    {HUD_SCALE_COMMANDS, "Move Camera", "Mover cámara", "", PreviewZL, {1197, 249}, {150, 15}, HudSampleAnchor::TopRight},
    {HUD_SCALE_COMMANDS, "Auto-run", "Correr automáticamente", "", PreviewDpad, {1197, 262}, {150, 15}, HudSampleAnchor::TopRight},
    {HUD_SCALE_MEMO, "Story", "Historia", "", PreviewZR, {1228, 706}, {89, 20}, HudSampleAnchor::BottomRight},
    {HUD_SCALE_SPEECH, "Speech bubble", "Bocadillo", "Roll up!", PreviewSpeechCenter, {683, 241}, {512, 157}},
    {HUD_SCALE_INTERACTION, "Interaction prompts", "Acciones de interacción", "", PreviewTalk, {724, 409}, {380, 100}},
    {HUD_SCALE_NPC_NAME, "NPC name and marker", "Nombre y marcador de PNJ", "Kenny Rohan", PreviewNpcTriangle, {614, 352}, {170, 53}},
    {HUD_SCALE_WORLD_MARKER, "World marker", "Marcador del mundo", "", PreviewMarker, {1007, 237}, {48, 48}},
    {HUD_SCALE_ENEMY_MARKER, "Enemy marker", "Marcador enemigo", "", PreviewEnemyMarker, {1002, 390}, {48, 44}},
    {HUD_SCALE_TIME_NOTICE, "Time-of-day notice", "Aviso de hora del día", "", PreviewNight, {640, 113}, {288, 70}},
    {HUD_SCALE_ITEMS, "Items window", "Ventana de objetos", "", PreviewItemsPlate, {640, 565}, {384, 118}},
    {HUD_SCALE_AUTOSAVE, "Autosave icon", "Guardado automático", "", PreviewAutosave, {84, 635}, {144, 144}, HudSampleAnchor::BottomLeft},
};

static const HudPreviewSample fight_samples[] = {
    {HUD_SCALE_ENEMY, "Enemy name", "Nombre del enemigo", "", PreviewEnemy, {640, 61}, {544, 88}, HudSampleAnchor::TopCenter},
    {HUD_SCALE_ENEMY, "Special attack", "Ataque especial", "Poison Hit", PreviewAttack, {640, 134}, {400, 40}, HudSampleAnchor::TopCenter},
    {HUD_SCALE_ENEMY_EFFECTS, "Enemy buffs / debuffs", "Efectos del enemigo", "", PreviewEffect, {816, 21}, {108, 40}, HudSampleAnchor::TopCenter},
    {HUD_SCALE_COMBAT_TEXT, "Buff / debuff", "Efectos de combate", "", PreviewDebuff, {640, 251}, {116, 56}},
    {HUD_SCALE_TIMING, "B prompt", "Indicador B", "", PreviewTimingDisk, {640, 360}, {156, 156}},
    {HUD_SCALE_COMBAT_TEXT, "Damage numbers", "Números de daño", "", PreviewDigit1, {815, 334}, {150, 68}},
    {HUD_SCALE_COMBAT_TEXT, "Miss / Resist", "Fallo / Resistencia", "RESIST", OverlayArtWithPreviewCount, {880, 425}, {200, 46}},
    {HUD_SCALE_CHANCE, "Chance", "Oportunidad", "Chance!", PreviewChance, {640, 490}, {400, 56}, HudSampleAnchor::BottomCenter},
    {HUD_SCALE_ARTS, "Arts", "Artes", "", PreviewArtDisk, {640, 606}, {592, 210}, HudSampleAnchor::BottomCenter},
    {HUD_SCALE_WARNING, "Warning / Stripes", "Aviso y franjas", "", PreviewWarning, {116, 700}, {232, 40}, HudSampleAnchor::BottomLeft},
    {HUD_SCALE_WARNING, "Warning / Stripes", "Aviso y franjas", "", PreviewWarning, {1164, 700}, {232, 40}, HudSampleAnchor::BottomRight},
};

static constexpr ImVec2 notification_center{1104, 366};

static const HudPreviewSample exploration_notices[] = {
    {HUD_SCALE_PARTY, "Party HUD", "Grupo", "", PreviewShulk, {83, 106}, {150, 260}, HudSampleAnchor::TopLeft},
    {HUD_SCALE_LANDMARK, "Landmark discovery", "Lugar emblemático", "", PreviewLandmark, {640, 346}, {656, 432}},
    {HUD_SCALE_ACHIEVEMENT, "Notifications", "Avisos", "", PreviewToast, notification_center, {344, 88}, HudSampleAnchor::RightCenter},
    {HUD_SCALE_AFFINITY, "Affinity Change", "Cambio de afinidad", "", PreviewAffinityRing, notification_center, {344, 88}, HudSampleAnchor::RightCenter},
};

static constexpr ImVec2 fight_target_center{685, 321};

static const HudPreviewSample fight_targeting[] = {
    {HUD_SCALE_PARTY, "Party HUD", "Grupo", "", PreviewShulk, {83, 106}, {150, 260}, HudSampleAnchor::TopLeft},
    {HUD_SCALE_TARGET, "Target reticle", "Retícula de objetivo", "", PreviewTarget, fight_target_center, {78, 78}},
    {HUD_SCALE_WORLD_HP, "Overhead HP", "Vida flotante", "", PreviewEnemyPin, {565, 387}, {68, 12}},
    {HUD_SCALE_AGGRO, "Aggro indicator", "Indicador de alerta", "", PreviewAggro, {fight_target_center.x + 120, fight_target_center.y + 20}, {128, 176}},
    {HUD_SCALE_SPELL_TARGET, "Spell target", "Objetivo de arte", "", PreviewSpellRing, {565, 425}, {92, 40}},
    {HUD_SCALE_VISION, "Incoming attack vision", "Visión de ataque", "", PreviewVision, {1128, 92}, {288, 180}, HudSampleAnchor::TopRight},
};

static ImVec2 hud_sample_anchor(const HudPreviewSample &sample) {
    switch (sample.anchor) {
    case HudSampleAnchor::TopLeft: return {0.f, 0.f};
    case HudSampleAnchor::TopRight: return {1280.f, 0.f};
    case HudSampleAnchor::TopCenter: return {640.f, 0.f};
    case HudSampleAnchor::RightCenter: return {1280.f, 360.f};
    case HudSampleAnchor::BottomLeft: return {0.f, 720.f};
    case HudSampleAnchor::BottomCenter: return {640.f, 720.f};
    case HudSampleAnchor::BottomRight: return {1280.f, 720.f};
    default: return sample.center;
    }
}

static void hud_sample_sprite(ImDrawList *draw, OverlayArt art, ImVec2 center, float width, float height) {
    if (art >= OverlayArtWithPreviewCount) return;
    const OverlaySprite &sprite = overlay_art[art];
    if (!sprite.width || !sprite.height) return;
    const float fit = ImMin(width / sprite.width, height / sprite.height);
    const float w = sprite.width * fit, h = sprite.height * fit;
    overlay_image(draw, art, center.x - w * .5f, center.y - h * .5f, w, h);
}

static void hud_sample_art(ImDrawList *draw, OverlayArt art, ImVec2 center, float width, float height) {
    if (art == PreviewDigit1) {
        constexpr OverlayArt digits[] = {PreviewDigit1, PreviewDigit2, PreviewDigit8, PreviewDigit0};
        const float digit_width = ImMin(width * .25f, height * .62f);
        for (int i = 0; i < IM_ARRAYSIZE(digits); ++i)
            hud_sample_sprite(draw, digits[i], ImVec2(center.x + (i - 1.5f) * digit_width, center.y),
                              digit_width, height);
    } else if (art == PreviewEffect || art == PreviewDebuff) {
        hud_sample_sprite(draw, PreviewEffect, ImVec2(center.x - height * .45f, center.y), width * .45f, height);
        hud_sample_sprite(draw, PreviewDebuff, ImVec2(center.x + height * .45f, center.y), width * .45f, height);
    } else {
        hud_sample_sprite(draw, art, center, width, height);
    }
}

static float hud_sample_text_midpoint(ImFont *font, float px, const char *str) {
    float top = FLT_MAX, bottom = -FLT_MAX;
    const char *cursor = str;
    while (*cursor) {
        unsigned code = 0;
        cursor += ImTextCharFromUtf8(&code, cursor, nullptr);
        const ImFontGlyph *glyph = font->FindGlyph(ImWchar(code));
        if (glyph && glyph->Visible) {
            top = ImMin(top, glyph->Y0);
            bottom = ImMax(bottom, glyph->Y1);
        }
    }
    return top <= bottom ? (top + bottom) * .5f * px / font->FontSize : px * .5f;
}

static bool hud_sample_composite(ImDrawList *draw, const HudPreviewSample &sample, ImVec2 center,
                                 float scale, bool en) {
    auto point = [&](float x, float y) {
        return ImVec2(center.x + x * scale, center.y + y * scale);
    };
    auto sprite = [&](OverlayArt art, float x, float y, float w, float h) {
        hud_sample_sprite(draw, art, point(x, y), w * scale, h * scale);
    };
    auto stretch = [&](OverlayArt art, float x, float y, float w, float h, float alpha = 1.f) {
        if (!overlay_art[art].width) return;
        const ImVec2 pos = point(x, y);
        overlay_image(draw, art, pos.x, pos.y, w * scale, h * scale, IM_COL32(255,255,255,int(alpha*255)));
    };
    auto mirror = [&](OverlayArt art, float x, float y, float w, float h, float alpha = 1.f) {
        const auto &image = overlay_art[art];
        if (!image.width) return;
        draw->AddImage(ImGui::GetIO().Fonts->TexID, point(x,y), point(x+w,y+h),
                       {image.max.x,image.min.y}, {image.min.x,image.max.y}, overlay_sprite_rgb | (ImU32(alpha * 255) << IM_COL32_A_SHIFT));
    };
    auto label = [&](const char *str, float x, float y, float size, float align = .5f,
                     ImU32 color = IM_COL32_WHITE, ImFont *face = nullptr) {
        ImFont *font = face ? face : ImGui::GetFont();
        float px = size * scale;
        const ImVec2 bounds = font->CalcTextSizeA(px, FLT_MAX, 0.f, str);
        ImVec2 pos = point(x,y);
        pos.x -= bounds.x * align;
        pos.y -= hud_sample_text_midpoint(font, px, str);
        draw->AddText(font, px, pos, color, str);
    };

    switch (sample.art) {
    case PreviewL:
        label(en ? "Target" : "Objetivo", 54, 0, 12, 1);
        sprite(PreviewL, 65, 0, 15, 15);
        sprite(PreviewR, 77, 0, 15, 15);
        return true;
    case PreviewZL:
    case PreviewDpad:
    case PreviewZR:
        label(sample.art == PreviewZL ? (en ? "Move Camera" : "Mover cámara") :
              sample.art == PreviewDpad ? (en ? "Auto-run" : "Correr automáticamente") :
              (en ? "Story" : "Historia"), sample.art == PreviewZR ? 26 : 54, 0, 12, 1);
        sprite(sample.art, sample.art == PreviewZR ? 35 : 62, 0, 15, 15);
        return true;
    case PreviewNpcTriangle:
        label(sample.example, 0, 0, 24);
        sprite(PreviewNpcTriangle, 0, 17, 26, 26);
        return true;
    case PreviewTalk:
        stretch(PreviewTalk, -190, -1, 180, 39);
        mirror(PreviewTalk, 10, -1, 180, 39);
        sprite(PreviewPromptDot, 0, -9, 28, 28);
        sprite(PreviewPromptDot, 0, 47, 28, 28);
        sprite(PreviewCommandY, -29, 18, 30, 30);
        sprite(PreviewCommandA, 29, 18, 30, 30);
        label(en ? "Trade" : "Intercambiar", -49, 18, 19, 1);
        label(en ? "Talk" : "Hablar", 48, 18, 19, 0);
        return true;
    case PreviewSpeechCenter: {
        constexpr float left = -256, right = 256, top = -59, bottom = 49, corner = 20;
        stretch(PreviewSpeechCenter, left+corner, top+corner, right-left-2*corner, bottom-top-2*corner, .88f);
        stretch(PreviewSpeechTop, left+corner, top, right-left-2*corner, corner, .88f);
        stretch(PreviewSpeechBottom, left+corner, bottom-corner, right-left-2*corner, corner, .88f);
        stretch(PreviewSpeechLeft, left, top+corner, corner, bottom-top-2*corner, .88f);
        stretch(PreviewSpeechRight, right-corner, top+corner, corner, bottom-top-2*corner, .88f);
        stretch(PreviewSpeechTL, left, top, corner, corner, .88f);
        stretch(PreviewSpeechTR, right-corner, top, corner, corner, .88f);
        stretch(PreviewSpeechBL, left, bottom-corner, corner, corner, .88f);
        stretch(PreviewSpeechBR, right-corner, bottom-corner, corner, corner, .88f);
        stretch(PreviewSpeechTail, -23, bottom-1, 24, 33, .88f);
        stretch(PreviewSpeechNameLeft, left, top-17, 18, 35);
        stretch(PreviewSpeechNameCenter, left+18, top-17, 118, 35);
        stretch(PreviewSpeechNameRight, left+136, top-17, 18, 35);
        label("Gem Man", left+77, top, 24);
        label(en ? sample.example : "¡Acercaos!", left+40, top+45, 24, 0, IM_COL32(43,38,33,255));
        return true;
    }
    case PreviewAutosave:
        sprite(PreviewSaveRim, 0, 0, 144, 144);
        sprite(PreviewSaveGlow, 0, 0, 80, 80);
        sprite(PreviewAutosave, 0, 0, 80, 80);
        return true;
    case PreviewTimingDisk:
        sprite(PreviewTimingDisk, 0, 0, 224, 224);
        sprite(PreviewTimingRing, 0, 0, 156, 156);
        sprite(PreviewTimingButton, 0, 0, 80, 80);
        return true;
    case PreviewMoon:
        sprite(PreviewMoon, -28, 0, 44, 44);
        label(sample.example, 20, 0, 23, .5f, IM_COL32(232,182,255,255), overlay_mincho);
        return true;
    case PreviewMap:
        sprite(PreviewMap, 0, 0, 176, 176);
        sprite(PreviewMapRim, 0, 0, 176, 176);
        draw->AddTriangleFilled(point(2,-9), point(-9,8), point(11,5), IM_COL32(232,239,90,255));
        for (int i = 0; i < 5; ++i)
            draw->AddCircleFilled(point(14+i*6.f, 7+i*4.f), 2.4f*scale, IM_COL32(232,239,90,255));
        return true;
    case PreviewWarning:
        if (sample.anchor == HudSampleAnchor::BottomLeft) {
            stretch(PreviewWarningGlow, -113, -74, 175, 76, .52f);
            stretch(PreviewWarningPlate, -108, -19, 108, 21);
            stretch(PreviewWarning, 3, -19, 81, 21);
            label(en ? "Warning!" : "¡Aviso!", -57, -8, 15);
        } else {
            mirror(PreviewWarningGlow, -62, -74, 175, 76, .52f);
            mirror(PreviewWarningPlate, 0, -19, 108, 21);
            mirror(PreviewWarning, -84, -19, 81, 21);
        }
        return true;
    case PreviewChance: {
        sprite(PreviewChance, 0, 0, 400, 56);
        ImFont *face = overlay_mincho;
        label(en ? "Chance!" : "¡Oportunidad!", 0, 0, 30, .5f, IM_COL32_WHITE, face);
        return true;
    }
    case PreviewArtDisk: {
        auto artIcon = [&](OverlayArt art, float x, float y, float size, int brightness) {
            const auto &image = overlay_art[art];
            if (!image.width || !image.height) return;
            const float fit = size / ImMax(image.width, image.height);
            const float halfWidth = image.width * fit * .5f;
            const float halfHeight = image.height * fit * .5f;
            draw->AddImage(ImGui::GetIO().Fonts->TexID,
                point(x - halfWidth, y - halfHeight), point(x + halfWidth, y + halfHeight),
                image.min, image.max, IM_COL32(brightness, brightness, brightness, 255));
        };
        constexpr OverlayArt icons[] = {PreviewArtEye, PreviewArtSide, PreviewArtBack,
                                        PreviewArtHeal, PreviewArtBreak, PreviewArtThrust};
        constexpr float offsets[] = {-208, -144, -80, 80, 144, 208};
        constexpr int brightness[] = {128, 138, 138, 255, 255, 138};
        for (int i = 0; i < IM_ARRAYSIZE(icons); ++i) {
            artIcon(PreviewArtDisk, offsets[i], 4, 53, brightness[i]);
            artIcon(icons[i], offsets[i], 4, 36, brightness[i]);
        }
        sprite(PreviewPromptDot, -272, 4, 28, 28);
        sprite(PreviewPromptDot, 272, 4, 28, 28);
        sprite(PreviewArtCooldownBase, -208, 4, 62, 62);
        sprite(PreviewArtCooldownArc, -208, 4, 62, 62);
        sprite(PreviewArtSelect, -80, 4, 69, 69);
        sprite(PreviewArtTalent, 0, 0, 68, 68);
        sprite(PreviewArtUp, 0, -50, 50, 37);
        sprite(PreviewArtDown, 0, 51, 49, 35);
        artIcon(PreviewArtRun, 0, 50, 17, 255);
        label(en ? "Back Slash: Attack from behind to deal additional damage." :
                   "Tajo trasero: Ataca por detrás para infligir daño adicional.", 0, 90, 20);
        return true;
    }
    case PreviewEnemy:
        sprite(PreviewEnemy, 0, 0, 544, 88);
        label("Lv 25", -197, 0, 19);
        label("Mad Upa", 0, 0, 25);
        sprite(PreviewEnemyDots, 208, 0, 63, 24);
        sprite(PreviewEnemyMarker, 208, 0, 20, 17);
        draw->AddRectFilled(point(-238,13), point(238,16), IM_COL32(62,45,33,255));
        draw->AddRectFilledMultiColor(point(-238,13), point(107,16), IM_COL32(223,81,75,255),
            IM_COL32(255,217,99,255), IM_COL32(255,217,99,255), IM_COL32(223,81,75,255));
        return true;
    case PreviewVision: {
        const auto card = [&](float y, OverlayArt image) {
            stretch(PreviewVision, -136, y - 34, 272, 68);
            // Clip the portrait layer against the blue caption band.
            draw->PushClipRect(point(-130, y - 29), point(130, y + 10), true);
            sprite(image, 0, y - 5, 151, 51);
            draw->PopClipRect();
            stretch(PreviewVisionBand, -136, y + 6, 272, 25);
            // The strongest rim lines sit at source rows 14 and 74.
            stretch(PreviewVisionRim, -144, y - 46, 292, 100);
        };
        ImFont *face = overlay_mincho;
        card(-47, PreviewVisionEnemy);
        label(en ? "Ripple Laser I" : "Láser ondulante I", -12, -28, 19, .5f,
              IM_COL32(232,250,255,255), face);
        sprite(PreviewVisionAttack, 118, -28, 31, 31);
        card(21, PreviewVisionReyn);
        label("449", 0, 40, 25, .5f, IM_COL32(232,250,255,255), face);
        sprite(PreviewVisionKO, 94, 40, 31, 31);
        stretch(PreviewVisionTimer, -144, 52, 288, 40);
        // The timer frame has its own vertical padding and line spacing.
        stretch(PreviewVisionTimerRim, -145, 45, 288, 55);
        sprite(PreviewVisionTimerFill, -20, 69, 240, 32);
        label("12", 110, 69, 21, .5f, IM_COL32(232,250,255,255), face);
        return true;
    }
    case PreviewLandmark: {
        sprite(PreviewLandmark, 0, 0, 656, 432);
        const char *caption = en ? "Landmark" : "Lugar emblemático";
        constexpr char name[] = "Glowing Obelisk";
        ImFont *standard = ImGui::GetFont();
        ImFont *mincho = overlay_mincho ? overlay_mincho : standard;
        // Match the text widths and ink centers measured in the gameplay capture.
        const float caption_size = 100.f * standard->FontSize /
            standard->CalcTextSizeA(standard->FontSize, FLT_MAX, 0.f, caption).x;
        const float name_size = 354.f * mincho->FontSize /
            mincho->CalcTextSizeA(mincho->FontSize, FLT_MAX, 0.f, name).x;
        label(caption, 0, -51, caption_size, .5f, IM_COL32(18,18,18,190));
        label(caption, 0, -53, caption_size, .5f, IM_COL32(196,196,196,255));
        label(name, 0, 1, name_size, .5f, IM_COL32(19,19,19,230), mincho);
        label(name, 0, -1, name_size, .5f, IM_COL32(225,225,225,255), mincho);
        return true;
    }
    case PreviewToast:
        sprite(PreviewToast, 0, 0, 344, 88);
        label(en ? "Achievement" : "Logro", -144, -13, 16, 0, IM_COL32(232,205,149,255));
        label(en ? "Seasoned Traveller" : "Viajero experimentado", -144, 12, 22, 0);
        return true;
    case PreviewNight:
        sprite(PreviewNightGlow, 0, 0, 266, 58);
        sprite(PreviewNight, -66, 0, 42, 42);
        label(en ? "Night-time" : "Noche", 14, 0, 23);
        return true;
    case PreviewEnemyMarker:
        sprite(PreviewEnemyPin, 0, 2, 40, 40);
        sprite(PreviewEnemyDots, 0, 0, 48, 18);
        sprite(PreviewEnemyMarker, 0, 0, 15, 13);
        return true;
    case PreviewAggro: {
        const auto &arrow = overlay_art[PreviewAggro];
        if (!arrow.width) return true;
        const float dx = fight_target_center.x - sample.center.x;
        const float dy = fight_target_center.y - sample.center.y;
        const float distance = hypotf(dx, dy);
        const ImVec2 facing(dx / distance, dy / distance);
        const auto rotate = [&](float x, float y) {
            return point(-x * facing.y - y * facing.x, x * facing.x - y * facing.y);
        };
        const float w = sample.size.x * .5f, h = sample.size.y * .5f;
        draw->AddImageQuad(ImGui::GetIO().Fonts->TexID,
                           rotate(-w,-h), rotate(w,-h), rotate(w,h), rotate(-w,h),
                           arrow.min, {arrow.max.x, arrow.min.y}, arrow.max, {arrow.min.x, arrow.max.y},
                           overlay_sprite_rgb | IM_COL32_A_MASK);
        return true;
    }
    case PreviewTarget: {
        const auto &arm = overlay_art[PreviewTarget];
        if (arm.width) {
            for (int i = 0; i < 4; ++i) {
                const ImVec2 corners[] = {{-13,-36},{13,-36},{13,-20},{-13,-20}};
                ImVec2 quad[4];
                for (int j = 0; j < 4; ++j) {
                    const ImVec2 p = corners[j];
                    quad[j] = i == 0 ? point(p.x,p.y) : i == 1 ? point(-p.y,p.x) :
                              i == 2 ? point(-p.x,-p.y) : point(p.y,-p.x);
                }
                constexpr ImU32 red = IM_COL32(251,77,66,255);
                const ImVec2 uv[] = {arm.min,{arm.max.x,arm.min.y},arm.max,{arm.min.x,arm.max.y}};
                draw->AddImageQuad(ImGui::GetIO().Fonts->TexID, quad[0],quad[1],quad[2],quad[3],
                                   uv[0],uv[1],uv[2],uv[3],red);
            }
        }
        sprite(PreviewTargetDot, 0, 0, 32, 32);
        return true;
    }
    case PreviewEnemyPin:
        draw->AddRectFilled(point(-33,-3), point(33,3), IM_COL32(28,37,41,255));
        draw->AddRectFilled(point(-33,-3), point(17,3), IM_COL32(87,190,237,255));
        return true;
    case PreviewAffinityRing:
        sprite(PreviewToast, 0, 0, 344, 88);
        // Positions are measured from the visible face of the plate in the reference.
        label(en ? "Affinity Change" : "Cambio de afinidad", -145, -16, 18, 0, IM_COL32(232, 213, 184, 255));
        sprite(PreviewAffinitySharla, -135, 7, 31, 31);
        sprite(PreviewAffinityShulk, -98, 7, 31, 31);
        sprite(PreviewAffinityRing, -135, 7, 34, 34);
        sprite(PreviewAffinityRing, -98, 7, 34, 34);
        sprite(PreviewAffinityHeart, -29, 8, 21, 21);
        return true;
    case PreviewItemsPlate:
        stretch(PreviewItemsPlate, -192, -59, 384, 118);
        label(en ? "Items" : "Objetos", -171, -40, 20, 0);
        label(en ? "Collect all" : "Recoger todo", -171, 4, 17, 0, IM_COL32(57,49,42,255));
        sprite(PreviewCommandA, 158, 33, 28, 28);
        return true;
    case PreviewShulk: {
        constexpr ImU32 gold = IM_COL32(232,208,156,255);
        constexpr OverlayArt portraits[] = {PreviewShulk, PreviewReyn, PreviewSharla};
        constexpr const char *hp[] = {"2370 / 2404", "4549 / 4549", "2111 / 2111"};
        constexpr OverlayArt status[] = {PreviewPartyBarrier, PreviewPartyDefense, PreviewPartyAura};
        ImFont *face = overlay_mincho;
        constexpr float gauge_left = -73, gauge_top = -96, gauge_scale = .92f;
        stretch(PreviewGauge, gauge_left, gauge_top, 164 * gauge_scale, 35 * gauge_scale);
        const float disk_x = gauge_left + 17 * gauge_scale;
        const float disk_y = gauge_top + 17 * gauge_scale;
        sprite(PreviewGaugeDisk, disk_x, disk_y, 30 * gauge_scale, 30 * gauge_scale);
        sprite(PreviewGaugeIcon, disk_x, disk_y + 2, 29 * gauge_scale, 29 * gauge_scale);
        sprite(PreviewGaugeGlint, gauge_left + 63 * gauge_scale, disk_y, 45, 45);
        for (int i = 0; i < 3; ++i) {
            const float y = i * 58.f;
            sprite(portraits[i], -47, y-32, 63, 55);
            label("Lv", -14, y-24, 13, 0, gold, face);
            label("26", 7, y-24, 17, 0, IM_COL32_WHITE, face);
            stretch(PreviewPartyEXP, -14, y-21, 43, 16);
            stretch(PreviewPartyHPBack, -72, y-2, 124, 8);
            const auto &bar = overlay_art[PreviewPartyHP];
            if (bar.width)
                draw->AddImage(ImGui::GetIO().Fonts->TexID, point(-72,y), point(51,y+4),
                               bar.min, bar.max, IM_COL32(84,189,249,255));
            label("HP", -72, y-8, 13, 0, gold, face);
            label(hp[i], -49, y-8, 16, 0, IM_COL32_WHITE, face);
        }
        sprite(PreviewPartyDown, -60, 16, 32, 32);
        sprite(PreviewPartyUp, -60, 73, 32, 32);
        for (int i = 0; i < IM_ARRAYSIZE(status); ++i)
            sprite(status[i], -7 + i * 18.f, 13, 25, 25);
        sprite(PreviewPartyPoison, -7, 31, 25, 25);
        return true;
    }
    default:
        return false;
    }
}

static void hud_preview_draw_samples(bool en, ImVec2 lo, ImVec2 hi, bool block_input) {
    const HudPreviewSample *samples = exploration_samples;
    unsigned count = IM_ARRAYSIZE(exploration_samples);
    switch (hud_preview_mode) {
    case HudPreviewMode::ExplorationNotices:
        samples = exploration_notices; count = IM_ARRAYSIZE(exploration_notices); break;
    case HudPreviewMode::Fight:
        samples = fight_samples; count = IM_ARRAYSIZE(fight_samples); break;
    case HudPreviewMode::FightTargeting:
        samples = fight_targeting; count = IM_ARRAYSIZE(fight_targeting); break;
    default: break;
    }
    const float fit = ImMin((hi.x - lo.x) / 1280.f, (hi.y - lo.y) / 720.f);
    if (fit <= 0.f) return;
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const ImU32 backdrop = IM_COL32(18, 30, 37, 255);
    const ImVec2 margin((hi.x - lo.x - 1280.f * fit) * .5f,
                        (hi.y - lo.y - 720.f * fit) * .5f);
    lo.x += margin.x;
    lo.y += margin.y;
    hi = ImVec2(lo.x + 1280.f * fit, lo.y + 720.f * fit);

    draw->AddRectFilled(lo, hi, backdrop);
    draw->PushClipRect(lo, hi, true);

    HudPreviewHit hits[IM_ARRAYSIZE(exploration_samples) + IM_ARRAYSIZE(fight_samples)];
    for (unsigned i = 0; i < count; ++i) {
        const auto &sample = samples[i];
        const bool custom = hud_scale_group_enabled(hud_preview_disabled, sample.group);
        const float scale = custom ? hud_preview_scale / 100.f : 1.f;
        const ImVec2 anchor = hud_sample_anchor(sample);
        ImVec2 center(lo.x + (anchor.x + (sample.center.x - anchor.x) * scale) * fit,
                            lo.y + (anchor.y + (sample.center.y - anchor.y) * scale) * fit);
        if (sample.art == PreviewAffinityRing) {
            const float notice_scale = hud_scale_group_enabled(hud_preview_disabled, HUD_SCALE_ACHIEVEMENT)
                ? hud_preview_scale / 100.f : 1.f;
            // Stack the visible card edges even if their scale settings differ.
            constexpr float plate_top = 16.f - 44.f, plate_bottom = 71.f - 44.f;
            center.y = lo.y + fit * (anchor.y + (notification_center.y - anchor.y + plate_bottom) *
                                    notice_scale - plate_top * scale + 6.f);
        }
        const float width = sample.size.x * fit * scale;
        const float height = sample.size.y * fit * scale;
        const int first_vertex = draw->VtxBuffer.Size;
        if (!hud_sample_composite(draw, sample, center, fit * scale, en)) {
            hud_sample_art(draw, sample.art, center, width, height);
            if (sample.example[0]) {
                ImFont *font = ImGui::GetFont();
                const ImVec2 text = ImGui::CalcTextSize(sample.example);
                const float fraction = ImMin(28.f * fit * scale / ImGui::GetFontSize(),
                    ImMin(width * .86f / ImMax(1.f, text.x), height * .72f / ImMax(1.f, text.y)));
                const float font_size = ImGui::GetFontSize() * fraction;
                const bool location = sample.group == HUD_SCALE_MAP;
                const float x = location ? center.x + 37.f * fit * scale - text.x * fraction
                                         : center.x - text.x * fraction * .5f;
                const float y = center.y - hud_sample_text_midpoint(font, font_size, sample.example);
                draw->AddText(font, font_size, {x+fit, y+fit}, IM_COL32(0,0,0,230), sample.example);
                draw->AddText(font, font_size, {x, y}, IM_COL32_WHITE, sample.example);
            }
        }
        HudPreviewHit &hit = hits[i];
        hit = {{FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX}, sample.group,
               en ? sample.label : sample.spanish};
        for (int v = first_vertex; v < draw->VtxBuffer.Size; ++v) {
            const ImVec2 pos = draw->VtxBuffer[v].pos;
            hit.box[0] = ImMin(hit.box[0], pos.x);
            hit.box[1] = ImMin(hit.box[1], pos.y);
            hit.box[2] = ImMax(hit.box[2], pos.x);
            hit.box[3] = ImMax(hit.box[3], pos.y);
        }
    }
    draw->PopClipRect();

    // Sample hit rectangles are already in screen coordinates.
    const float region[] = {lo.x, lo.y, hi.x - lo.x, hi.y - lo.y};
    if (!block_input) hud_preview_pick(en, lo, hi, hits, count, region, region, false, false);
}
