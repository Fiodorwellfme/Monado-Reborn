# HDR10 draw inventory

Pass numbers refer to the named capture. Shader hashes below are content hashes.

**Options blur composite** uses the layout `layTex` pair `667acba11fccef3f` / `6800de7120f4d600`. In Options recapture 3111 it enters pass 002 and samples a 640×360 RGBA16F blur and the current RGBA8 target. Those bindings and the four-index draw distinguish it from other uses of the pair. Monado HDR now keeps this draw in the scene and sends the following eligible Options controls through the same HUD compositor as the title. The SDR backdrop uses Paper White, and UI Brightness controls the separated overlay. In Options frame 7656 (2026-11-30 00:11, `build/monado_hdr.log`), the blur boundary at pass 739 used the full 2560×1440 viewport. Subsequent Layout layFont in pass 747 used a 1536×864 viewport with X offset 512 (line 12346) at 60% field HUD scale. Monado HDR now uses this Options blur boundary to mark the menu open for HUD sizing in both SDR and HDR. In-game verification is pending.

**Options slider fill** uses the shared `layTex` pair `81502cc47d5be13e` / `22d2d0ca8e135fe4` with the same 248×16 texture in format 0x4d in both slots. Options frame 3445 in `build/monado_hdr.log` shows three source-alpha blended four-index draws at lines 4015, 4037 and 4062, with slider-sized viewports and green fills visible in pass image 175. This capture uses the native PQ route during opening. The subsequent split front-end route needs an explicit match to draw these fills over their tracks on the HDR HUD. Live confirmation is pending.

| Draw | VS / FS | Evidence |
|---|---|---|
| Route Warning stripes | `81502cc47d5be13e` / `22d2d0ca8e135fe4` | Two 232×40 textures in format 0x4d and a Warning panel viewport. |
| Minimap route dots | `1683e251045be13e` / `8b0e20708e135fe4` | 16×16 dot and 144×144 mask, both format 0x4d. |
| Battle timing ring | `667acba11fccef3f` / `b46dac89bce794ea` | 384-index alpha-blended mesh with a 32×32 mask in format 0x4d. |
| Autosave icon and glow | `667acba11fccef3f` / `2f27feadc02db328` | Bottom-left six-index quads with 144×144 or 80×80 format 0x4d textures. Frame 6563, draw lines 13434–13468 in `build/monado_hdr.log`, output pass 224. The captured loading dimmer leaves them on the scene. The Monado HDR match routes the standard sprites to the HUD and additive sprites to its glow attachment. |
