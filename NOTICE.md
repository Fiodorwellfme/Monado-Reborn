# NOTICE

Monado is an independent project, not affiliated with or endorsed by Nintendo or Monolith Soft. *Xenoblade
Chronicles* is a trademark of Nintendo. This repository contains no game code, assets, keys, firmware or system
fonts (see `CONTRIBUTING.md`, Article I). Players must supply files extracted from their own copy.

## Derived work

| Component | Origin | License | Where |
|---|---|---|---|
| AArch64→C generator (`gen.py`, `lifter.py`, `simd_c.py`, `analyze.py`, `nso.py`, `sym.py`) | [LASRecomp](https://github.com/peiikai/LASRecomp) by Peiikai, commit `136f679` | MIT | `tools/lifter/` |
| Runtime (loader, dispatch, kernel, IPC, services, NVN→Vulkan, Maxwell shader translator) | LASRecomp, commit `136f679` | MIT | `runtime/` |
| Optional cheats (damage, rewards, enemy HP, no fall damage), Exit to desktop rows, 99 save slots, dedicated Quick Step slot | [Monado II](https://github.com/brendonbusker/Monado-II) by the Monado II contributors, commit `69e593a` | MIT | `runtime/hle/cheats_*`, `title_exit*`, `system_exit*`, `desktop_exit_caption*`, `expanded_save*`, `quickstep_*`, `runtime/ui/cheats_controls.h`, their hooks in `games/xcde/patches.py` (see `docs/guides/CHEATS_AND_MODS.md`) |

Every edit to a copied file is marked `[XCDE]` (the project's working name) and listed in `docs/UPSTREAM.md`.

## Reference only (no code copied)

| Project | License | Use |
|---|---|---|
| ssbu-recomp (Denkishi), commit `938e66b` | GPL-3.0 | design reference; copying code requires an ADR accepting GPL-3.0 for the whole project |
| B2recomp (K0NL) | GPL-3.0 | design reference |
| Other Switch recomps and PC ports reviewed for ideas (commits and issues) | various | listed in `docs/reference/RECOMP_KNOWLEDGE.md`; no code copied |

## Third-party components in this repository (`third_party/`)

| Component | License |
|---|---|
| Dear ImGui | MIT (`third_party/imgui/LICENSE.txt`) |
| SMAA (reference shader and lookup textures) | MIT-style (`third_party/smaa/LICENSE.txt`) |
| AMD FidelityFX API headers (FSR 3.1 / frame generation) | MIT |
| NVIDIA Streamline headers (DLSS) | MIT (`third_party/streamline/license.txt`) |
| weeping-of-the-empire (daniel-madrid-07, fe2345e8) | MIT (`third_party/weeping-of-the-empire/LICENSE`); the Linux AMDGPU GTT / dma-buf guest heap is adapted in `runtime/platform/linux_gpu.h` and the Vulkan import in `runtime/nvn/vulkan/exec.c`; its visibility-scoped feedback copies are the design reference for `resolve_feedback` (no code copied); the ordered Vulkan recording queue is adapted in `runtime/nvn/vulkan/vkq.c` / `vkq.h` |
| Optional native AMD FSR 3.1.4 upscaler and Vulkan backend, SDK 1.1.4 (`c6efa6bf7f2027b3ec94f28578bb5965eabb9e55`) | AMD SDK MIT terms (`third_party/fsr3_native/LICENSE-AMD.txt`); fetched at build time from GPUOpen-LibrariesAndSDKs/FidelityFX-SDK; Linux adapter/preparation described in `third_party/fsr3_native/README.md` |
| FSR 4 Lite capture tooling (bbport, `third_party/fsr4cap`) | GPL-2.0-or-later, pinned commit `0fc2921c45f8ff3900f6bfa43a299e9a4f532af4` (`third_party/fsr4cap/LICENSE`); used only to prepare AMD's model files on the player's PC, never linked into the runtime |
| bcdec (BC texture decoding) | MIT or public domain (Unlicense), at the user's choice |
| Recomp Achievements SDK (elripalda/RecompAchievements, `ba51afd`), with rcheevos and cJSON | Recomp Achievements License 1.0, free for games (`third_party/rl_achievements/LICENSE`); rcheevos MIT (`third_party/rl_achievements/sdk/third_party/rcheevos/LICENSE`); cJSON MIT (`third_party/rl_achievements/sdk/third_party/cjson/LICENSE`). Compiled into the game only (`runtime/host/rl_achievements_sdk.c`); the licence does not cover launchers, so Monado's launcher does not use it |

## Linked at build time (not in this repository)

| Component | License |
|---|---|
| SDL3 | zlib |
| Vulkan headers / loader, Vulkan Memory Allocator | Apache-2.0 / MIT |
| shaderc (glslang, SPIRV-Tools) | Apache-2.0 |
| FFmpeg 9.0.2 (minimal LGPL build: VP9/Vorbis/WebM, no GPL components; `scripts/build_ffmpeg.sh`) | LGPL-2.1+ |
| libopus | BSD-3-Clause |
| Capstone, Unicorn, lz4 (build-time Python tools, not linked into the game) | BSD-3-Clause / GPL-2.0 / BSD-2-Clause |

## Optional vendor binaries (not redistributed; each user downloads them)

| Component | Use |
|---|---|
| AMD FidelityFX SDK 1.1.4 signed DLL (`amd_fidelityfx_vk.dll`) | FSR 3.1 upscaling and frame generation |
| NVIDIA Streamline 2.14.16 + DLSS DLLs | DLSS |
| Button icon packs from GameBanana (CompC: "Xbox control layout", "PS5 DualSense control layout", CC BY-NC-ND) | controller prompts; installed by the user into `mods/` |

`tools/package/install_dlss.py` retrieves Streamline 2.14.16 from NVIDIA-RTX's official GitHub release, verifies the pinned archive SHA-256 and installs production x64 binaries into the ignored `build/` directory. The release's licence files are retained in `sdk/sl/licenses/` and `build/dlss-licenses/`; source control contains no vendor binaries. The existing local packager preserves these files and the source/hash manifest when present.

## Microsoft Visual C++ runtime (Windows packages)

`tools/package/make_portable.py` copies the x64 VC++ 2015-2022 runtime DLLs that `amd_fidelityfx_vk.dll` imports
(`msvcp140.dll`, `vcruntime140.dll`, `vcruntime140_1.dll`, and any redistributable dependencies they need) from the
build machine's Visual Studio redistributable or `System32` into the package, as Microsoft's redistributable terms
allow for app-local deployment. They are not part of this repository. Without them FSR 3 fails to load with
`ERROR_MOD_NOT_FOUND` on a PC that never installed the redistributable.

## Optional native FSR 4.1.2 Lite INT8 ([XCDE] T-FSR4-LITE)

Native standalone backend from bbport contributors, GPL-2.0-or-later, pinned
commit 0fc2921c45f8ff3900f6bfa43a299e9a4f532af4. See
`third_party/fsr4_native/LICENSE` and README for local adaptations. The optional
component is built separately; dynamic loading does not remove GPL obligations
for a distributed combined work. Core MIT notices remain unchanged.

AMD FidelityFX SDK 2.4.0 / Upscale 4.1.2 Lite shaders and model weights are prepared
locally from AMD's public SDK. The full SDK licence, including the MIT exception
covering its upscaler DLLs, is preserved at
`third_party/fsr4_native/LICENSE-AMD-SDK.md` and in FSR-enabled packages.
This native Linux port (ADR 0012) and its explicit Lite selection are unofficial.

## HDR tone mapping

Monado adapts the PsychoV35 tone mapper from [NX2navi](https://github.com/tangerineturtle1/NX2navi/blob/main/THIRD_PARTY_NOTICES.md), which credits the following upstream RenoDX work. The broader scene mapper description below refers to NX2navi's port.

| Upstream adaptation | Source and copyright | License | Where |
|---|---|---|---|
| RenoDX scene mapper for this game and its PsychoV35 tone mapper: the finite cone response in LMS with its mean, deficit and midpoint chroma, the highlights, shadows and purity grading, the exact fit to the target gamut, the mid grey anchor and tone slope of the game's curve, and the hue clip emulation, ported from HLSL and Slang to GLSL (the paths its scene mapper takes; without eye adaptation) | [https://github.com/clshortfuse/renodx](https://github.com/clshortfuse/renodx) @ `59bd6f606a5d105bc6de52627332703c840443be` (`src/shaders/tonemap/psychov/test35.hlsl`, `src/games/zelda-oot-oz/scene_tonemap.slangi`, `shared.h`; setting names, ranges and defaults of its `addon.cpp`), Copyright (C) 2026 Carlos Lopez | MIT | `tools/hdr/72c28b6200_fs.glsl` (embedded by `runtime/nvn/vulkan/exec.c`) |
