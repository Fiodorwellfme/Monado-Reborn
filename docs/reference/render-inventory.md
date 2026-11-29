# XCDE UI draw inventory

Content hashes identify programs across captures. Texture sizes, viewport geometry and draw order distinguish uses of shared programs. The captured frames below are from Monado v2. See the [Vulkan executor](../../runtime/nvn/vulkan/exec.c) and [HUD scaling rules](../../runtime/ui_scale.h) for the ported classifiers.

| Draw | VS / FS content hashes | Role and evidence |
|---|---|---|
| Layout glyphs | VS `1ab787fcb8842a77`, `ebabf577426310ba`, `6e9cb8abbdb6526a` | The vertex shaders transform the unit quad with vertex constant buffer 3 rows 5 and 6 before applying the per-glyph rectangle in attribute 2. Row 0 stores depth separately. See `ui_scale_element` and `ui_scale_glyph_quad`. |
| Reward text | Shared layout programs | EXP, AP and SP, including their glow, use the same upper-left anchor as the party HUD. See the reward bounds in the [HUD scaling test](../../tests/native/test_ui_scale.c). |
| Arts palette atlas | `8035ea9b9af67e59` / `b46dac89bce794ea` | Bottom HUD draws sample a 2560×2080 atlas. Compare `pass_3001_197.png` and `pass_3904_205.png` for the palette before and after a scale jump. |
| Directional Arts indicator | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite with an 80×80 texture in the Arts indicator region. See `pass_6726_207.png` and the matching draw in `hdr_v2_hud.log`. |
| Route Warning stripes | `81502cc47d5be13e` / `22d2d0ca8e135fe4` | Four-index draws with two 232×40 textures. At 1280×720 the viewports are (0, 680, 232, 40) and (1048, 680, 232, 40). See `pass_6726_203.png`. The Minimap tile uses the same program with a 144×144 viewport near the upper right. |
| Route Warning side glow | `667acba11fccef3f` / `2f27feadc02db328` | Corner sprites with 232×64 or 200×112 textures near the Warning stripes in frame 6726. |
| Route Warning label | Layout glyph VS / `8cb487e7c14cf9bb` | Text near a bottom corner after the Warning stripes in the same frame. See frame 6726 in `hdr_v2_hud.log`. |
| Cutscene pause footer and prompts | Context-dependent | A full-width bar, its top rule and the right-aligned Unpause Event and Skip Event prompts retain the native layout. See the footer bounds in the HUD scaling test. |
| NPC speech bubble | `f39db69c7fec4b72` / `e3e86ad310e794ea` | Window panel tiles with an 88×56 or 88×72 texture begin the bubble. The tail, nameplate and glyphs follow within its bounds. See `pass_5703_223.png` and `ui-f9-20261129-224724.log` around lines 47108–47182. |
| World interaction prompt | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite with a 224×48 action background. Glyphs and button icon follow, with 32×32 dimmed selector dots around them. See `pass_2454_220.png` and the same log at lines 30182–30209. |
| Field tent and exclamation markers | `8035ea9b9af67e59` / `b46dac89bce794ea` | Single-instance four-index icons from the 672×384 atlas in format 0x4d. See `pass_12792_195.png` and `ui-f9-20261129-224724.log`, lines 57280–57289. Both markers inherited the top-left HUD anchor at 60% before the exemption. |
| World target reticle | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprites use 48×80 and 80×48 arm textures and 40×40 and 56×56 centre layers. The centre follows a 16×16 world marker from a 160×40 atlas, with an offset between their world attachment points. Frame 5021 shows a 49-pixel horizontal offset. See `pass_4766_211.png` and `ui-f9-20261129-231721.log`, lines 26579–26631. |
| Loading logo layers | `667acba11fccef3f` / `2f27feadc02db328` | The 584×584 backdrop identifies the loading stack. Shared 80×80 and 144×144 overlays follow in the same frame, with a 248×504 static emblem. See `pass_434_170.png` and `ui-f9-20261129-233925.log`, lines 3609–3651. |
| Animated loading emblem | `81502cc47d5be13e` / `22d2d0ca8e135fe4` | Four-index draw sampling two 248×504 textures. See frame 434, lines 3630–3635 of the same log. |
| Enemy marker | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite with a 56×56 texture and a 44.8×44.8 guest quad. See `pass_5021_227.png` and `ui-f9-20261129-234241.log`, lines 10765–10824, for the marker, centre dot and arms. |
