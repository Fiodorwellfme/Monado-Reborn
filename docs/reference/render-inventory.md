# XCDE UI draw inventory

Content hashes identify programs across captures. Texture sizes, viewport geometry and draw order distinguish uses of shared programs. The captured frames below are from Monado v2. See the [Vulkan executor](../../runtime/nvn/vulkan/exec.c) and [HUD scaling rules](../../runtime/ui_scale.h) for the ported classifiers.

| Draw | VS / FS content hashes | Role and evidence |
|---|---|---|
| Layout glyphs | VS `1ab787fcb8842a77`, `ebabf577426310ba`, `6e9cb8abbdb6526a` | The vertex shaders transform the unit quad with vertex constant buffer 3 rows 5 and 6 before applying the per-glyph rectangle in attribute 2. Row 0 stores depth separately. See `ui_scale_element` and `ui_scale_glyph_quad`. |
| Options sword banner | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite sampling the 496×88 BC texture from `mnu030_cont03.wilay`, texture 1. Vanilla Options title replay, frame 1130, `options.log` lines 1697–1709 and `pass_069.png`. |
| Options title shadow | `1ab787fcb8842a77` / `ccc3653e158b51c9` | The first seven-instance glyph draw adds the dark, soft silhouette. It samples the red channel of the 2052×2144 standard font atlas once, then computes wide coverage in the fragment shader. Fragment CB3 row 3 supplies shadow RGB (0.24314, 0.2, 0.17647), and row 4 is (-0.1, 0.075, 3, 0). See frame 1130, `options.log` lines 1710–1722 and `pass_070.png`. |
| Options title face | `1ab787fcb8842a77` / `01d12398c94b9eef` | The next seven-instance draw on the same atlas and with the same layout transform uses the tighter glyph coverage and foreground RGB (0.98824 per channel). At 2560×1440 the foreground first changes pixels 22 px below the banner top, over a banner whose visible height is 161 px. See frame 1130, `options.log` lines 1723–1735 and `pass_071.png`. |
| Reward text | Shared layout programs | EXP, AP and SP, including their glow, use the same upper-left anchor as the party HUD. See the reward bounds in the [HUD scaling test](../../tests/native/test_ui_scale.c). |
| Arts palette atlas | `8035ea9b9af67e59` / `b46dac89bce794ea` | Bottom HUD draws sample a 2560×2080 atlas. Compare `pass_3001_197.png` and `pass_3904_205.png` for the palette before and after a scale jump. |
| Bottom HUD strip | `667acba11fccef3f` / `2f27feadc02db328` | Two premultiplied six-index draws sample the same 640×80 format 0x4d texture. In `last_game.log`, lines 34368–34375 use the bottom-center viewport at 80%, while frame 19975 lines 691333–691340 use native size. Both halves now use the Arts palette anchor. |
| Directional Arts indicator | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite with an 80×80 texture in the Arts indicator region. See `pass_6726_207.png` and the matching draw in `hdr_v2_hud.log`. |
| Route Warning stripes | `81502cc47d5be13e` / `22d2d0ca8e135fe4` | Four-index draws with two 232×40 textures. At 1280×720 the viewports are (0, 680, 232, 40) and (1048, 680, 232, 40). See `pass_6726_203.png`. The Minimap tile uses the same program with a 144×144 viewport near the upper right. |
| Route Warning side glow | `667acba11fccef3f` / `2f27feadc02db328` | Corner sprites with 232×64 or 200×112 textures near the Warning stripes in frame 6726. |
| Route Warning label | Layout glyph VS / `8cb487e7c14cf9bb` | Text near a bottom corner after the Warning stripes in the same frame. See frame 6726 in `hdr_v2_hud.log`. |
| Save and Load footer prompts | Native layout and button atlas | The right-aligned commands use `under_mc/announce_01_mc` and its siblings. Guest function `0x70002660e0` measures each label and places it to the left of the previous command. Guides 70 and 71 use cell 6 for A and cell 5 for Y in the 512×256 `menu/image/icon_button.wilay` atlas. The keyboard variant uses spare cell 31 for Del. See `xcde_save_footer_items` in [expanded_saves.c](../../runtime/hle/expanded_saves.c) and `atlas_draw` in [kbicons.c](../../runtime/services/kbicons.c). |
| Cutscene pause footer and prompts | Context-dependent | A full-width bar, its top rule and the right-aligned Unpause Event and Skip Event prompts retain the native layout. See the footer bounds in the HUD scaling test. |
| NPC speech bubble | `f39db69c7fec4b72` / `e3e86ad310e794ea` | Window panel tiles with an 88×56 or 88×72 texture begin the bubble. The tail, nameplate and glyphs follow within its bounds. See `pass_5703_223.png` and `ui-f9-20261129-224724.log` around lines 47108–47182. Gem Man in `pass_43974_223.png` also uses 88×8 and 8×72 slices, a 40×56 tail, 24×48 nameplate tiles and instanced body/name glyphs. See capture log lines 61997–62053. In `pass_57524_226.png`, the four-glyph Shop draw was grouped with the command legend because it overlapped the right-side layout bounds. The name now follows the speech bubble before the right-side classifiers run. See capture log lines 85438–85454. The 24×16 indicator between the tail and text in `pass_3703_225.png` used native scale and broke the sequence. Compare `pass_3833_225.png` at 100%. See log lines 45318–45347. In `pass_24659_228.png`, the 32×32 projected speaker triangle immediately precedes the bubble tiles. The native tail is the scaling pivot. See log lines 261608–261651. In `pass_5074_221.png`, the bubble begins directly with the corner tile. The renderer reads the current tail from the command list before scaling the panel, including bubbles with no interaction prompt. In `pass_42053_221.png`, the bubble crosses the scaled guest viewport boundary at host x≈1955 on a 2256-wide target. Scaled speech draws use the widened UI clip path so the window edge clips the bubble. See the attached frame 42053 log, lines 16973–17037. A 672×384 projected shop marker appears between the nine panel tiles and the tail in `pass_38904_224.png` and `pass_40525_227.png`. The lookahead skips the atlas draw to read the tail. The attached badge uses the bubble transform when drawn after the nine panel tiles and before the tail, as in `pass_12790_218.png` (`last_game.log`, lines 57106–57149). The standalone tent in `pass_10720_219.png` uses the World Markers group (line 41145). See capture log lines 37888–37953 and 64044–64109. In the December 1 speech trace, the panel grows every four rendered frames at about 120 FPS (frames 5817–5845). Two node-zero tracks move together across seven openings: track 0 with 17 keys in range 0–16 and track 13 with eight keys in range 0–10. The focused trace at 17:10:54.072–17:10:54.276 ties the changing panel width to track 0, including the settle after key 4. The layout evaluator interpolates the opening transform at fractional game-frame times above 30 FPS before composing the node with its parent. |
| World interaction prompt | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite with a 224×48 action background. Glyphs and button icon follow, with 32×32 dimmed selector dots around them. In `pass_43974_223.png` and `pass_44524_223.png`, the dots kept native scale while the Talk plate, label and icon used 50%. The dots now share the prompt anchor through the fade. See capture log lines 62575–62598 and 75423–75446. See `pass_2454_220.png` and the same log at lines 30182–30209. The battle Revive variant uses a 456×72 sprite for both the plate and its enlarged glow. Its label and B icon follow, after the native 32×32 selector dots. See `pass_59896_202.png` and `ui-f9-20261130-174454.log`, lines 12905–12947. |
| Field tent and exclamation markers | `8035ea9b9af67e59` / `b46dac89bce794ea` | Single-instance four-index icons from the 672×384 atlas in format 0x4d. See `pass_12792_195.png` and `ui-f9-20261129-224724.log`, lines 57280–57289. Both markers inherited the top-left HUD anchor at 60% before the exemption. |
| World target reticle | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprites use 48×80 and 80×48 arm textures and 40×40 and 56×56 centre layers. The 40×40 dot and 56×56 layer immediately follow a 16×16 world marker from a 160×40 atlas. Their positions may differ substantially. Frame 5461 shows a 76.3-pixel vertical offset, which fell outside the previous proximity rule. See `pass_5461_223.png` and `ui-f9-20261129-234912.log`, lines 10657–10669. In `pass_21450_230.png`, the target marker is clipped but the dot and arms still draw. Their capture log viewports have different anchors at 50%. See lines 248733–248772. See `pass_4766_211.png` and `ui-f9-20261129-231721.log`, lines 26579–26631. |
| Enemy buff and debuff icons | `8035ea9b9af67e59` / `b46dac89bce794ea` | Four-index draws from the 448×280 status atlas above the enemy plate. In `pass_18869_233.png`, the status icon took a different horizontal anchor from the plate. See `last_game.prev.log`, lines 28459–28462. Party uses of the same atlas retain the party anchor. |
| Overhead HP bars | `667acba11fccef3f` / `2f27feadc02db328` and `81502cc47d5be13e` / `22d2d0ca8e135fe4` | The 56×24 bar sprites and adjacent 24×24 highlights share the overhead HP setting with the masked fill. The fill has two 40×8 textures and a 40×8 viewport. Compare `pass_18869_223.png`, `pass_18869_225.png` and `pass_18869_227.png` for the accumulating blue bars. See `last_game.prev.log`, lines 27930–28016. |
| Floating combat text | `8035ea9b9af67e59` / `b46dac89bce794ea`, `f39db69c7fec4b72` / `e3e86ad310e794ea`, and layout glyph programs | Damage digits use four-index quads from a 792×88 atlas. In `pass_17208_215.png`, consecutive digits had translations 33 guest pixels apart and used distinct anchors at 50%. See capture log lines 31928–31935. Adjacent digits on the same baseline now share an anchor. Status notices such as Protection use a sequence of 32×32 arrow layers followed by instanced text. Paralysis also uses a 144×48 status icon after its nine glyphs. See `pass_16919_224.png`, capture log lines 16912–16955. Damage immunity uses the same 144×48 atlas after the last glyph layer, including when its icon is farther from the arrow during animation. Compare `pass_5367_207.png` with `pass_5369_207.png`. Standalone Miss and Resist use the 1852×2196 atlas with four and six instances respectively. See `pass_18409_238.png` and `pass_19074_236.png`, log lines 181280–181315 and 218812–218847. Compare `pass_18869_227.png` and `pass_18869_229.png`. See `last_game.prev.log`, lines 28019–28170. In `pass_153227_219.png`, Block uses five 1852×2196-atlas glyph instances and the same foreground program as Miss and Resist (lines 40229–40264). |
| Treasure chest name and Examine prompt | `667acba11fccef3f` / `2f27feadc02db328`, layout glyphs, and `8035ea9b9af67e59` / `b46dac89bce794ea` | A 32×32 down marker precedes name glyphs. The 224×48 action plate, label, and 512×256 button atlas follow later. See `pass_17854_215.png`, capture log lines 48991–49026 and 49415–49434. In `pass_13097_217.png`, the same triangle texture is followed by 14 glyph instances in the earlier pass. See lines 36639–36670. |
| Items loot window | `f39db69c7fec4b72` / `e3e86ad310e794ea` | Nine 16×16 tiles in formats 0x44 and 0x42 form the centered window. The list, icons, highlight, and footer follow. See `pass_49894_221.png`, capture log lines 67509–67607. |
| Item pickup icon | `8035ea9b9af67e59` / `b46dac89bce794ea` | The 416×320 atlas supplies the icon for the 344×88 item notification. The atlas draw used native scale while the notification used 50%. See `pass_53321_221.png`, capture log lines 82158–82181. |
| Time-of-day notice | Layout glyphs and `667acba11fccef3f` / `2f27feadc02db328` | Night-time is a centered label from the 1852×2196 font atlas followed by an 80×80 moon sprite. Both used native size in `pass_1721_212.png`. See capture log lines 16162–16189. In `pass_2113_209.png`, the glyphs scale at 50% while the following 80×80 icon stays native. See log lines 16250–16257. In `pass_10207_220.png`, the 288×72 sheen draws with both ordinary and additive blending, followed by additive 32×32 and 24×24 sparkles. Both sheen layers, the sparkles, icon and label use the native notice position around (640, 312) in guest pixels. See `last_game_SHEEN.log`, lines 32201–32272. |
| Affinity notification hearts | `8035ea9b9af67e59` / `b46dac89bce794ea` | The 480×64 hearts atlas follows the masked portraits and rings inside the 344×88 notification. In `pass_8487_229.png`, the plate used the right-center anchor, the portraits and rings used bottom-right, and the hearts were native. See capture log lines 23544–23577. |
| Enemy rose status indicator | `8035ea9b9af67e59` / `b46dac89bce794ea` and `667acba11fccef3f` / `2f27feadc02db328` | A 224×56 atlas supplies both the projected icon and the one above the enemy bar. The bar version includes two 96×32 sprites and a 48×48 glow. See `pass_5922_220.png`, log lines 100277–100280 and 100707–100722. In `pass_136610_198.png` (`last_game.log`, lines 6298–6317), a 24×24 format `0x4d` sprite at guest address `7288eac000` draws between the two bar layers and the 48×48 glow. Both used viewport x=480.06 while the icon and bar used x=691.20. The cap and glow now follow the bar’s top-center anchor. |
| Enemy attack indicator particles | `667acba11fccef3f` / `2f27feadc02db328` | The 32×32 and 408×64 additive draws follow the Poison Hit plate. Both were native at 50% in `pass_16772_235.png`. See log lines 115755–115770. |
| Critical hit flare | `667acba11fccef3f` / `2f27feadc02db328` | Two 392×256 layers and three additive layers (312×264, 112×96, and 112×80) precede the digits in `pass_6607_208.png`. See log lines 107236–107267. In `pass_59103_221.png`, intervening sprites and status text separate the flare from its three digits. Their 50% viewport offsets differ by 22.50 pixels horizontally (`last_game.prev.log`, lines 96792–96866). In `pass_48857_224.png`, the four-digit damage number has a first-glyph anchor 44.99 pixels left of the flare anchor (`last_game.log`, lines 7720–7765). The renderer reads the full digit run and compares its center to the flare before reusing the flare anchor. |
| Spell target indicators | `667acba11fccef3f` / `2f27feadc02db328` | Six-index format `0x4d` sprites in `pass_55264_220.png`. Projected 48×48 arrows and 152×64 ring layers follow the overhead HP bar (lines 14432–14455). The party highlight uses paired 184×80 frame textures and 48×48 arrows (lines 15024–15047). The projected overlay uses the overhead bar anchor and the party overlay uses the top-left anchor. |
| Buff Effect notification icons | `8035ea9b9af67e59` / `b46dac89bce794ea` | The Check prompt and effect symbol come from 512×256 and 448×280 atlases. Their transforms differed from the 344×88 plate in `pass_17403_244.png`. See log lines 149058–149087. |
| Projected NPC name during fade | Layout glyph programs with a 2052×2144 font atlas | Désirée's seven-glyph glow and foreground are drawn ahead of the speech bubble and before an interaction marker is visible. All seven layers stayed native in `pass_10808_223.png`. See `last_game_name.log`, lines 39050–39077. The field label uses a local bottom-center anchor during that fade. Kenny Rohan’s 11-glyph name follows a 32×32 selector. They shared a viewport whose Y offset moved from 356.65 to 357.55 in `pass_8200_217.png` and `pass_8201_217.png` (lines 14990–15021 and 25937–25968). The name uses its own layout origin so the selector’s movement stays on the selector. The wider 17-glyph Colony 9 Resident label uses the same layout in `pass_30412_220.png`, capture log lines 11843–11870. In `pass_10460_215.png` and `pass_10462_219.png`, the same projected triangle uses Layout layTex `667acba11fccef3f` / `2f27feadc02db328`, six indices, blend factors 2/6 and a 32×32 format `0x4d` texture at guest address `728a847000`. The first triangle used a native viewport and the second used a half-size viewport (`last_game.log`, lines 39140–39147 and 51613–51620). The triangle and following name use the NPC names and markers group without the action-dot screen-edge test. In `pass_40154_223.png` the name used a viewport Y offset of 251.92. In `pass_40155_223.png` the triangle appeared and both used 231.61 (`last_game.log`, lines 63751–63754 and 76094–76101). The name keeps its own bounds anchor, and the triangle uses the preceding name anchor when it matches the same position. |
| Loading logo layers | `667acba11fccef3f` / `2f27feadc02db328` | The 584×584 backdrop identifies the loading stack. Shared 80×80 and 144×144 overlays follow in the same frame, with a 248×504 static emblem. See `pass_434_170.png` and `ui-f9-20261129-233925.log`, lines 3609–3651. The field animation previously identified as a loading spinner is Auto-save. See `pass_91465_218.png` and `pass_17121_225.png`. The latter draws the icon and spinner as three 144×144 and three 80×80 sprites at lines 13383–13406 of `last_game.log`, including a 144×144 texture at guest address `728687d000`. The field sprites share the Auto-save group and bottom-left anchor. |
| Animated loading emblem | `81502cc47d5be13e` / `22d2d0ca8e135fe4` | Four-index draw sampling two 248×504 textures. See frame 434, lines 3630–3635 of the same log. |
| Press Any Button | `6e9cb8abbdb6526a` / `a273bfef2c460957`, and `1ab787fcb8842a77` / `01d12398c94b9eef` or `8cb487e7c14cf9bb` | Seven instanced four-index glyph draws use the 2052×2144 font atlas after the 600×80 title sprite. See the 1720×720 replay frame 597, pass 175, in `route2.log` lines 2699–2723. The prompt and all loading emblem layers use the physical right edge at native size with Screen edges enabled. Compare `title-1280/build` and `title-1720/build` in the ultrawide test captures. |
| Enemy marker | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprite with a 56×56 texture and a guest quad up to 44.8×44.8. The game reduces the quad with distance. See `pass_5021_227.png` and `ui-f9-20261129-234241.log`, lines 10765–10824, for the marker, centre dot and arms. |
| Story Memo panel | `667acba11fccef3f` / `2f27feadc02db328` | Six-index sprites draw the 536×56 backdrop and 616×184 pages before the lower-right controls and arrows. See `pass_8272_212.png` and `ui-f9-20261130-000518.log`, lines 13775–13967. The 64×64 left arrow begins at x=619 of the 1280-wide guest frame and shares the anchor with the right arrow. In `pass_210.png`, the detached arrow uses 64×64 glow and core sprites. See `build/last_game.log`, lines 11374–11397. The collapsed Story shortcut uses seven five-glyph layers from the 1852×2196 atlas and a 48×48 button sprite (`pass_91465_218.png`, lines 39709–39740). It uses the Story Memo bottom-right anchor without a visible panel. |
| Story Memo Area bubble | `f39db69c7fec4b72` / `e3e86ad310e794ea` | Two 80×80 and one 96×80 format 0x25 slices precede two label draws in `pass_421.png`. They used native size with the Story Memo at 77%. The bubble and its text now use the Story Memo’s bottom-right anchor. See `build/last_game.log`, lines 20074–20096. |
| Distant enemy indicators | `667acba11fccef3f` / `2f27feadc02db328` and `8035ea9b9af67e59` / `b46dac89bce794ea` | Frame 7985 shows the 56×56 marker texture at 36.1×36.1 guest pixels, the 64×24 indicator strip at 49.3×16.9, and the 160×40 atlas icons at 12.9–13.7 pixels square. See `pass_7985_218.png` and `ui-f9-20261130-002500.log`, lines 8575–8602. |
| Party Gauge linked-dots icon | `667acba11fccef3f` / `2f27feadc02db328` | Two 32×32 six-index sprites occupy guest bounds (17, 17)–(49, 49). Scale with the top-left gauge. See `pass_4799_222.png` and `ui-f9-20261130-003428.log`, lines 17238–17247. |
| Chance plate and additive glow | `667acba11fccef3f` / `2f27feadc02db328` | The 400×56 plate and the 376×72, 376×24, 120×16, 160×184 and 168×184 glow sprites share the bottom-center anchor with Chance text. Frame 4799 had both native and scaled draws in this effect, producing separated images. See the same log, lines 18546–18580. |
| Chance text | `1ab787fcb8842a77` / `8cb487e7c14cf9bb` | Glyphs inside the 400×56 Chance plate immediately after it. In `pass_3155_223.png` the plate used the scaled viewport and the seven-glyph English label used the full viewport. See `ui-f9-20261130-004228.log`, lines 20800–20808. |
| Enemy banner indicator strip | `667acba11fccef3f` / `2f27feadc02db328` | The 64×24 strip inside the 544×88 enemy banner scales from the banner’s top-center anchor. Water Upa’s strip formerly matched the world-marker exemption. Grom Nebula’s 20×20 icon from the 160×40 atlas already scaled. See `pass_6039_225.png`, `pass_5714_219.png`, and `ui-f9-20261130-004700.log`, lines 18583–18607 and 9476–9480. |
| Target squares and directional arrows | `667acba11fccef3f` / `2f27feadc02db328` | Six-index world sprites. The 304×304 outer square and 144×144 diamond sprites share the reticle centre. The two diamond layers can also draw without the outer square, as in `pass_6055_219.png`. See `ui-f9-20261130-011345.log`, lines 8924–8985. The 128×176 arrow texture rotates to point at the target. See `pass_3914_213.png` and `ui-f9-20261130-010150.log`, lines 17277–17286 and 17642–17646. Frame 6495, lines 26575–26579, shows the arrows taking the top-centre HUD anchor before the exemption. |
| Area title card | `667acba11fccef3f` / `2f27feadc02db328` and `1ab787fcb8842a77` / `8cb487e7c14cf9bb` | The 1024×296 illustration starts the title card. The area name, horizontal rules and glow sprites follow. In `pass_2671_180.png` the Satorl Marsh art retained native scale while these subsequent layers shrank. See `ui-f9-20261130-114422.log`, lines 38722–38893. The separate masked white line uses `81502cc47d5be13e` / `22d2d0ca8e135fe4` with 1024×296 and 1280×8 inputs. In `pass_6033_181.png` it draws before the illustration and is followed by the sparkle trail, which uses six-index sprites sampling a 288×288 format `0x4d` texture. The generic HUD rule anchored those sprites to the upper-right corner. See `ui-f9-20261130-115139.log`, lines 113778–113813. In `pass_430.png`, the additive 1280×240 outline sprites used a half-size viewport while the illustration used the full viewport. See `build/last_game.log`, lines 55526–55534 and 55637–55644. |
| Landmark panel backdrop | `81502cc47d5be13e` / `2ce1fef6d2fe4bd0` | Four-index draw with blending disabled. It samples a 344×88 mask, an 8×8 intermediate, and the presented color attachment it writes to. The foreground panel is a separate blended 344×88 sprite. In `ui-f9-20261130-124037.log`, lines 9629–9651 show the 94% draw using the HUD backdrop snapshot, while lines 17452–17464 show the 100% draw bypassing that path. Frame 12371 ends at `pass_12371_197.png`. The native-size match uses an identity backdrop snapshot. |
| Menu backdrop and returning field HUD | FS `b46dac89bce794ea` on a full-screen backdrop composite | The same FS draws regular HUD sprites, including the minimap, with different draw state. In `ui-f9-20261130-130311.log`, `pass_3051_195.png` (line 33287) shows the returning HUD at native size and `pass_3053_195.png` (line 41058) shows its configured scale. The HUD bypass now requires the menu backdrop in the current frame. |
| Affinity Change portrait rings | `667acba11fccef3f` / `2f27feadc02db328` | Full-size 32×32 ring quads follow masked portraits (`4fc8fb32ce0e7f7e` / `e306e8d82c797fe4`, 576×192 atlas and 32×32 mask). The ring bounds match the preceding portrait viewport. In `pass_106269_241.png`, the action selector exemption left the rings above and to the left of their scaled portraits. See `ui-f9-20261130-171040.log`, lines 53088–53113. |
| Minimap frame and clock | `667acba11fccef3f` / `2f27feadc02db328` for the 176×176 upper-right frame sprites | In frame 134664, the frame, masked tiles, cone, icons and clock used native size while the Arts palette stayed scaled. The frame now identifies the following minimap draws for the top-right anchor. See `ui-f9-20261130-171040.log`, lines 71555–71755, and `pass_134664_221.png`. |
| Vision cards and battle controls | `667acba11fccef3f` / `2f27feadc02db328` for the 272×72 card sprite | In `pass_148117_222.png`, the Elemental Bullet cards, surrounding effects and controls were scaled at 70% around top center. The card identifies the right-anchored group. The centered Thunderbolt II cards use a shared top-center anchor for their sprites, text, 256×72 masked portrait viewports and horizontal streak. See `pass_16919_224.png`, capture log lines 16967–17081. See `ui-f9-20261130-171040.log`, lines 82662–83110. |
| Minimap route dots | `1683e251045be13e` / `8b0e20708e135fe4` | 16×16 dot and 144×144 mask, both format 0x4d. In `pass_38765_204.png` the two 72-index route batches retain a 432×432 host viewport while the map tiles use 259.2×259.2. See `build/last_game.log`, lines 30663–30670. The route now uses the map’s top-right HUD anchor. |

The Main Menu, Area Map, and System Menu share the one-input backdrop (`667acba11fccef3f` / `b46dac89bce794ea`) and two-input feedback fade (same VS, FS `6800de7120f4d600`). Both draw a four-index quad with a 640×360 format `0x29` blur in slot 0. The feedback fade also samples the active scene in slot 1 and can run before live field widgets draw, as in the System Menu entry frame 3838. The one-input backdrop and confirmed menu trim or dimmer mark the HUD sizing handoff. In `pass_154866_199.png`, `pass_185272_192.png`, and `pass_189242_194.png`, the HDR feedback fade logged zero opacity before the field HUD drew at native size. See `last_game.log`, lines 24340–24346, 92384–92390, and 109118–109124. The HDR routing boundary now records the feedback fade separately from the HUD sizing handoff.

Frame 79860 (`ui-f9-20261130-173412.log`, lines 9516–9727, 9774–9875 and 10846–11040) shows the minimap cone, icons, clock, enemy banner and attack caption, and command legend using native scale. The enemy backdrop uses `81502cc47d5be13e` / `2ce1fef6d2fe4bd0` with a 544×80 mask, 8×8 intermediate and the scene. The attack caption begins with 568×80 sprites. The reporter confirmed that disabling multi-draw indirect corrected the live Warning plate and stripes. HUD draws that go through per-draw viewport classification now bypass that batching path.

### Affinity Change portrait rings

The white rings use Layout layTex `667acba11fccef3f` / `2f27feadc02db328` with a blended six-index draw and a single 32×32 format 0x4d texture. In Monado V2 F9 pass 5932, `last_game.log` lines 345269–345282 show alternating Layout layIcon portraits (576×192 atlas and 32×32 mask) and rings centered on the preceding portraits. The portraits use the 70% HUD transform while the ring draws use the full viewport. Matching each ring to its portrait gives both the same bottom-right anchor.

**Title screen** uses Layout layTex `667acba11fccef3f` / `2f27feadc02db328`. The 600×80 opening sprite and 992×504 logo are six-index blended draws with a single ten-level format `0x4d` texture (`pass_2485_176.png`, `last_game.log`, lines 3952–3955 and 4280–4283). These draws mark the title layout for native sizing without a gameplay blur boundary. The earlier saved pass has native viewports. In `pass_2265_176.png`, the opening sprite and following glyphs use a 1280×720 viewport on the 2560×1440 target (`last_game.log`, lines 3907–3927). The title boundary is detected before presented-target and preview gating using the shader pair, texture format and dimensions. The logged mip count describes the Vulkan backing texture.

**Main Menu opening trim** uses Layout layTex `667acba11fccef3f` / `2f27feadc02db328` with a single 368×8 format 0x4d texture, blending, and six indices. In the December 1 Monado V2 F9 capture (frame 12331), the scene composite draws at full 1280×720 in pass 716 (`last_game.log`, lines 104673–104678). The two trim draws start pass 717 at lines 104679–104686 with 640×360 viewports at 50% HUD scale. Their appearance after the same frame's feedback blur identifies the handoff to native menu sizing.

### Minimap location caption and battle timing prompt

In frame 872740, the 56×56 moon sprite and the following Barren Moor glyph layers use the top-center anchor (`last_game.log`, lines 1323193–1323224). The minimap and clock use the top-right anchor. The location caption now shares the minimap anchor. The centered battle timing prompt combines a 224×224 backdrop sprite, the 384-index ring, and a 96×96 button sprite. All three used native size in `pass_872740_217.png` (lines 1324573–1324584) and now use the same center anchor. The centered white-blue timing flash in `pass_151841_220.png` is a six-index Layout layTex quad with a 488×488 format `0x4d` texture (`last_game.log`, lines 24364–24367). It uses the same Battle timing prompt group and center anchor. The disk and horizontal streak visible in `pass_26424_214.png` come from two earlier blended four-index draws into the scene, using `6471a01cb01ab300` / `e5045f7ea32dd918` with 32×32 and 64×64 format `0x25` textures. Both use the Battle timing prompt group and center anchor. See `last_game.log`, lines 13126–13132 and 14804–14807.

### Barren Moor scene tint and distant target capture

The full-frame scene tint shares the battle timing flare programs `6471a01cb01ab300` / `e5045f7ea32dd918`. In frame 50505, two blended four-index draws use the same 64×64 format `0x25` input without the timing disk. At 50% HUD scale their viewport shrank to (640, 360, 1280, 720) on a 2560×1440 target, leaving a visible rectangle in `pass_50505_194.png`. See `last_game.log`, lines 26165–26171. The 64×64 timing streak now requires the 32×32 disk on the same target in the same frame.

In the Aqua Nebula capture ending at `pass_197.png`, the 40×40 target dot and 56×56 center layer draw without a preceding world marker. Both retain a 2560×1440 viewport at 50%, while the arms use separate 1280×720 viewports with different origins. See `last_game.log`, lines 10798–10828. The dot now starts the center sequence without relying on the marker.

### Title-screen color grade at 1× render scale

The title screen uses the **scene color grade and tone map** variant from post-processing section 66 (VS content `964ede7b65a2ef30`, FS content `dd4383c61188347e`). The fullscreen four-index draw samples four textures, including the scene in slot 1, with blending disabled. In the December 1 title-screen captures, `last_game.log` lines 3846–3853 show frame 2323 at 4K Ultra Performance. All inputs have unit scale and HUD Scale 80% shrinks the 1280×720 grade viewport to 1024×576, visible in `pass_2323_175.png`. Lines 6077–6084 show frame 2632 at 4K Performance, where the corresponding viewport fills 1920×1080 in `pass_2632_175.png`. The draw is now recognized as a scene composite even at 1×.

### Live HUD scaling preview

The configurator displays the full game scene in SDR and HDR, fitted between its controls. The Vulkan executor records the classified HUD rectangles after applying their viewport transforms for the preview's click targets. Available elements follow the game state.

### Landmark discovery and achievement notifications

Frame 5210 shows a centered Landmark discovery banner and a right-edge Achievement card. In `last_game.prev.log`, the achievement backdrop uses the shared 344×88 notification composite at line 19675, followed by its panel sprite and two glyph strings at lines 19682–19694. The landmark uses a 656×432 layout sprite followed by title and subtitle glyph layers at lines 19827–19886. Their 1920×1080 viewports are native size while the HUD uses 80%. The center banner and right-edge card now have separate scaling groups.

The 1720×720 ultrawide report shows the Quest Updated, Affinity Chart Updated, and Tutorial Added badges near x=1198, while the cards begin at x=1395. The Reputation Change emblem and stars detach in the same direction. Its card and portrait move together. The runtime records up to eight 344×88 plates per frame, including stacked cards, and refreshes the draw position for duplicate backdrop and foreground bounds. Small layout sprite or atlas quads inside a recently drawn plate share the right-center anchor. Glyphs, masked portraits and their rings can match any plate in the stack. The projected field and enemy marker atlases retain their own paths. These bounds come from the report screenshots and the shared plate captures.

The decoded `menu/image/icon_system.wilay` texture 0 (224×64, format 0x44) contains the Tutorial Added speech bubble, Quest Updated exclamation and Affinity Chart handshake art. The quest emblem also has a standalone 32×32 copy in `mnu003.wilay` texture 3. The Reputation Change forest emblem matches the third cell of `icon_area.wilay` texture 0 (280×56), and the star art matches `mnu003_cont01.wilay` texture 10 (80×32). The live Quest and Affinity captures both bind the 224×64 system atlas. The live Reputation capture binds the 280×56 area atlas for the emblem. These draws share shader content hashes `8035ea9b9af67e59` / `b46dac89bce794ea` and use indexed mode 7 with four indices and one instance. The star art match remains based on the decoded asset.

At 1720×720 with Screen edges enabled, native notification events replayed on copied Gaur Plain saves kept the exclamation, handshake, and reputation emblem and stars attached to their cards at 100% and 60% HUD scale. Each card was captured beneath an Achievement. A replay queuing all three showed Quest and then Affinity in the lower slot. The Reputation fixture exercised the portrait ring without supplying a character portrait. See [capture index](render-captures.tsv) for draw references.

A scratch game run queued a native Achievement and Tutorial Added on a copied Gaur Plain save. Both cards were visible at 1720×720 and at 100% and 60% HUD scale. In frame 2486, pass 244, the tutorial bubble is a four-index atlas draw using `8035ea9b9af67e59` / `b46dac89bce794ea` and the 224×64 atlas at guest address `7289532000`. It shares the card's right-center transform with the adjacent Check button from the 512×256 atlas. The tutorial badge viewport is (440, 0, 1280, 720) at 100% and (952, 144, 768, 432) at 60%. See `combined-badges-100/run.log` lines 56079–56103 and `combined-badges-60/run.log` lines 56080–56104, with the screen captures in each run's `build/stack-2.png`.

The **Auto-run highlight** uses three six-index sprites with `667acba11fccef3f` / `2f27feadc02db328` and two 320×40 format 0x4d textures. The only 320×40 textures in the local menu image archives are `mnu012_cont01.wilay` textures 2 and 3. In replay frame 2554, pass 236, the highlight starts at guest x=960 and its sweep reaches x=1400. See `gaur-trace/trace.log` lines 53640–53652. All three quads follow the command legend's top-right anchor. The collapsed Story shortcut uses the bottom-right slot with the captured layout shader families, 48×48 button sprites and the 384×192 button atlas. The cutscene footer retains its authored layout.

The **circular minimap Auto-run status icon** uses an 88×88 format 0x4d sprite with `667acba11fccef3f` / `2f27feadc02db328`. The 1720×720 replay frame 2554 shows guest bounds (1059, 4)–(1130.4, 75.4), overlapping the circular map's left edge at x=1095. Its viewport used the centered 16:9 origin before the combined rule grouped it with the top-right map. See `combined-compact/run.log` lines 53461–53464 and the combined `compact-auto.png` captures.

The **expanded minimap** uses a 696×696 format 0x4d mask for its 256×256 map tiles and the 224×128 icon atlas. See `route3.log`, frame 2554, lines 17998–18206. Those draws keep the centered map viewport. The caption glyphs sample the 1852×2196 font atlas and the 56×56 day/night sprite uses the usual layout sprite pair. The clock digits can precede the day/night sprite when expanded. See lines 18212–18320. The expanded mask identifies the map state so the caption layers keep their top-right anchor even without the compact rim. Compare `compact-map.png`, `expanded-map.png` and `auto-run.png` at 100% and 60% HUD scale in the 1720×720 replay.

### World-space preview selection

Frame 11179 shows a world flag, enemy awareness badges, a targeting reticle, and aggro arrows on the live HUD attachment (`pass_11179_223.png`). In `last_game.log`, the 672×384 world-marker atlas appears at line 18679. The targeting center and arms follow at lines 18683–18719. Enemy badges use 56×56 and 64×24 sprites and the 160×40 icon atlas (lines 18655–18675). The aggro arrows use a 128×176 layout sprite (line 18945). These groups now register preview click rectangles and retain native size until scaling is enabled.
# XCDE render inventory

## Presentation

The **temporal reconstruction output** feeds the existing Vulkan presentation draw. With FSR 3.1 or FSR 4 and a fixed game-relative scale, its size comes from that scale and the scene aspect. The quality preset reduces the scene input relative to this target. The presentation draw samples the reconstructed image into the window viewport, which can be smaller or larger. Follow `output_scale` in [output_scale.c](../../runtime/nvn/output_scale.c) and `vk_present_draw` / `post_process` in [post.c](../../runtime/nvn/vulkan/post.c).
## Grass color and depth

The grass color draws use transform-feedback output in vertex stream 1
(24-byte stride) and instance records in stream 2 (56-byte stride).

| Draw | VS / FS content hashes | Capture evidence |
|---|---|---|
| 48-index instanced grass color batch | `3999c9b97be1b9bd` / `5d3a69e10eb69b04` | Monado v2 frame 9401 gains grass color between images 086 and 087 after a transform-feedback write and a `0x21` barrier. |
| 30-index grass color batch | `28a1f7dce965ef1e` / `dd86f4091aefb114` | With EQUAL depth and depth writes disabled, pass 091 fills the tufts at the good camera angle (frame 8248), while some stay dark at the bad angle (frame 10328). |
| 30-index grass depth draws | `2958029a97d16d30` / `705ab908a79a2f68` and `cd7868e8522b06e2` / `97249b66c6b0463c` | Pass 085 in both camera captures. The depth and color batches have matching instance-count distributions within each frame. |

In Linux diagnostic frame 10470, all 48 matched instance ranges agreed
between the depth and color draws. Ten color draws bound stream 1
differently from their depth counterparts. For example, the 275-instance
48-index draw uses guest range `7263f11400+384000` in both passes. The
depth draw binds that heap range directly (readback log line 1457).
Transform feedback writes 18,432 bytes at that address again (line
7680), and the color draw redirects the binding (line 7691).

Transform feedback now invalidates overlapping writer snapshots before
subsequent draws resolve their vertex bindings. Gameplay validation on
an RX 7900 XTX confirmed correct grass at the affected camera position
with DMA-BUF import and skinning hoisting both active.

## Host Options and HUD scaling overlays

These ImGui overlays use a local atlas assembled from the extracted XCDE menu
resources. The pack layout and source slices are listed in
[pack_overlay_skin.py](../../tools/extract/pack_overlay_skin.py), and the host
draws are in [overlay_skin.h](../../runtime/ui/overlay_skin.h).

| Resource | Role in the host overlays | Source |
|---|---|---|
| Common window frame | Nine-slice panels and HUD selection corners | `menu/image/common_window_b.wilay`, slices 0–8 |
| Common menu row and ring | Dark category bars, green active category and selected HUD element, and slider knob | `menu/image/common_window_menu.wilay`, slices 7, 0, and 4 |
| Options sword banner | Original translucent ring-and-blade backdrop for both host menu titles, with labels drawn separately | `menu/image/mnu030_cont03.wilay`, texture 1 (496×88); `overlay_title` in `runtime/ui/overlay_skin.h` |
| Common brown menu plate | Keyboard shortcut label backgrounds in the overlay controls | `menu/image/common_menu_brown.wilay`, slice 0 |
| Change and present button cutouts | Neutral and focused button states | `common_change_button.wilay` and `common_present_button.wilay`, slices 0–2 |
| Horizontal scrollbar and sub-window edge | Slider track and fill, and footer divider | `common_scrollbar_hr_base.wilay`, `common_scrollbar_hr_body.wilay`, and `common_window_sub_under.wilay` |
| Standard font atlas | English and Spanish UI labels | `menu/font/standard.wifnt` and the corresponding exported DDS |

The 24×40 neutral and focused button end caps use a one-GOB mip-zero block height for their ten BC7 block rows. The RomFS overlay path in `runtime/services/kbicons.c` uses that height before decoding the slices.

The host overlay backdrop is a present-shader blur of the final game scene.
Options uses the blurred scene behind its frameless fullscreen layout. HUD Scaling draws a sharp
preview inside a separate viewport and leaves the blurred scene behind the
controls. See `present_composite` in [post.c](../../runtime/nvn/vulkan/post.c)
and `PRESENT_SAMPLE_GLSL` in [shaders.c](../../runtime/nvn/vulkan/shaders.c).

The Options tabs preserve the source row aspect ratio. Checkbox backplates
and focused HUD slider cursors reuse the neutral and blue button caps,
respectively. The Options scroll fade takes its color from the extracted
panel center.

The controller Back prompt uses the B glyph cropped from
`menu/image/icon_button_hud.wilay` slice 0. Dropdowns use the same focused
button slices as the other host controls. The backdrop samples a tighter
neighborhood with weighted taps to reduce visible HUD ghosting.

The neutral toggle backplate combines the controller icon’s circular alpha
with colors from the neutral button slice. The existing knob sprite marks
checked toggles.

Checked toggle backplates reuse the controller icon silhouette with the
selected Options tab’s green. The host title text uses the captured vanilla
coverage equations, atlas, colors and vertical alignment. See `title_layers`
in [pack_overlay_skin.py](../../tools/extract/pack_overlay_skin.py).

The host overlay slider knob uses texture 4 of `common_window_menu.wilay` (see `overlay_romfs.h`). The 24×24 source alpha reaches all four sides. `overlay_skin.h` adds a transparent two-texel atlas gutter and expands the quad around the original footprint.

### HUD sample scene assets

The local HUD preview composes optional original RomFS layers in the host overlay atlas. The source sheets and crop rectangles are listed in `load_preview_art` in [overlay_romfs.h](../../runtime/ui/overlay_romfs.h). The minimap preview colors texture 5 and clips it with mask texture 1 before layering rim texture 2 from `mnu013_cont01.wilay`. Fight samples reuse the `icon_arts`, `icon_enhance`, and `icon_battlefont` atlases, and the enemy, warning, Chance, and vision backplates use the corresponding inventory sources above. These previews compose static game resources with sample text and map their hit rectangles to the live HUD scale groups.

The Exploration preview uses the speech bubble corner crops and matching edge strips from `mnu008_1a`, tail from `mnu008_cont02` texture 0 and speaker tab from `mnu008_gauge01` textures 0–2. The Trade and Talk plate and empty selector come from `mnu058_cont01` textures 2 and 0. Autosave layers use `mnu002_cont01` textures 15, 26 and 27. The Fight preview uses the timing disk, outer ring and B glyph from `mnu025_cont01` textures 2–4. The brown enemy banner and special-attack stripe use `mnu021_cont01` textures 3 and 330. The Arts preview uses `mnu026_cont01` textures 10 and 21 for the lower and upper tabs, 13 for the complete talent disk, 25 and 33 for the regular disk and selection ring, and 43 and 44 for the cooldown ring. The `icon_arts` glyph crops in `load_preview_art` use the visible alpha bounds to center the glyphs inside the disks. See the optional RomFS source table in `runtime/ui/overlay_romfs.h` for atlas coordinates.

The supplemental HUD preview slides reuse the party gauge and linked-dots layers from `mnu022_cont01` textures 82, 83 and 85, the portraits from `icon_face`, the Landmark banner from `mnu016_cont01` texture 7, and the shared achievement, item, and location notification plate from `mnu003_cont01` texture 1. The target preview uses the arm and center layers from `mnu005_cont01` and the enemy eye layers from `mnu020_cont01`. The time notice uses the moon and sheen from `mnu015_cont01`.

Party HUD preview samples the 408×2280 `icon_face` atlas and the 1852×2196 `mincho.wifnt` face observed together in frame 50505, between the saved passes 198 and 199. The gauge uses the assembled three-segment `mnu022_cont01` plate (85), linked dots (82–83) and glint (2). The preview dims the colored area after the partial fill, preserving the original dividers and outline. The EXP strip and party arrows use `mnu023_cont01` textures 100 and 115–116. Status tiles use `icon_enhance`, and the HP rail and fill mask come from `mnu023_img01` and `mnu023_img02`.

Additional selectable samples use the NPC triangle from `mnu005_cont01` texture 2, aggro chevrons from `mnu005_cont02` texture 3, world spell target ring from `mnu055_cont01` texture 51 and affinity layers from `mnu003_cont01` textures 7 (portrait mask) and 9 (ring), `icon_face_s` and the single filled heart from `icon_relation`. The user’s Affinity Change reference shows those layers under a title on the shared notification plate. The items window sample uses the original `mnu053_cont01` paper plate as a representative background.

The preview uses the 144×144 Autosave rim and 80×80 emblem layers, a 176×176 minimap frame, and the 400×56 Chance plate. Arts spacing is calibrated to the user’s Mad Upa battle capture using the 1280×720 HUD coordinate system. Warning uses the original `mnu024_cont01` glow and a four-stripe crop with the opacity stepped down toward the outside of each corner cluster.

The user’s Ripple Laser Vision reference shows two stacked right-anchored cards and a separate timer strip. The preview uses `mnu028_cont01` textures 0, 3 and 30 for the cards, 31 and 54 for the attack type and KO badges, and 60, 70 and 171 for the timer plate, fill and edge glow. The blue enemy emblem and Reyn portrait come from `icon_face_vision`.

## Live level-of-detail settings

Environment Draw Distance scales the visibility cutoff and LOD transitions for recognized world props. The same setting drives single-LOD props through their final cutoff. Grass Distance drives MPF grid selection, authored placement cutoffs, and foliage material fade. The supported grass-only meshes in the Colony 9 and Tephra Cave prop streams use Grass Distance. The actor distance presets hook the known monster visibility thresholds.

### Live grass distance changes

The grid builders store their scaled radius in each new cell at +0x10
(`0x7000659914`, `0x700065a2dc`, and `0x700065b14c`).
Reselection keeps resident cells and their stored radii. The
56-byte packer squares that radius at `0x70006601c4` before its
placement visibility test. A live preset change previously updated
the selection radius while the retained cells still used the old one.
The refresh at `0x7000655d30` now recomputes those resident cutoffs
from their group descriptors. It uses the native 50-unit base radius
for default type-3 cells and preserves the zero-cutoff sentinel.

In the stationary December 4 Gaur Plain replay, the 3× → 10× switch
found 36,739 default type-3 cells still carrying a 150-unit cutoff.
Updating it to 500 raised the affected 24-index, 56-byte grass
batch from 195,093 to 206,951 submitted instances in each of the
depth and color passes. Loading directly at 10× submitted 206,948.
The corrected live run submitted 206,951 with the replay caches
enabled as well. See the [capture index](render-captures.tsv) for the pass and draw identifiers.

### Foliage CPU reuse

The native 56-byte packer at `0x7000660194` walks 16-cell blocks and advances at `0x7000660a7c`. Block reuse preserves the native instance order and writes only the 52 output bytes defined by the guest. The reuse key checks cell metadata and live placement bytes, transform inputs, destination counters, and guest register state. Moved-view reuse requires the complete block to stay between the native squared distance limits. A worker captures up to 256 fresh blocks per presented frame. Existing cells use the native or per-cell fallback when a block cannot be reused.

For grass submission in the Vulkan executor, the compatible draw scanner groups existing contiguous instance ranges for the grass depth, grass color, and shrub billboard programs listed above. Program, static vertex bindings, index data, and draw state constrain the grouping.

### Japanese gameplay subtitle cards

`runtime/hle/party.c` creates independent copies of the achievement layout
through guest factory `70001b7a30` and sets
`up_mc/pop_up_text_mc/rect_text_item_mc` through `70001b4570`. The real
notification continues to use its original layout. Wrapped rows share
the native fit bounds consumed at `700075ed78` and `700075ee5c`.

In `runtime/nvn/vulkan/exec.c`, the subtitle plate is identified by the
344×88 sprite and its position beside a party row. It uses VS
`667acba11fccef3f` and FS `2f27feadc02db328`. The duplicate lower plate
is offset four guest pixels and suppressed. The 408×2280 party portrait
atlas uses VS `4fc8fb32ce0e7f7e` and FS `e306e8d82c797fe4`. Its tint
alpha in fragment CB3 float 19 drives the caption's horizontal slide.

The subtitle glyph classifier recognizes the 1444×1520 Korean, 1916×1984
Simplified Chinese and 1948×1984 Traditional Chinese standard atlases.
Find these dimensions in the LAFT texture headers of
`romfs/menu/font/standard_kr.wifnt`, `standard_cn.wifnt` and
`standard_tw.wifnt` in a local dump. Wrap metrics and fallback overlay
glyph loading use the catalog's corresponding standard font.
