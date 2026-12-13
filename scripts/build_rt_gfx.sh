#!/usr/bin/env bash
# XCDE_EXE=build/other.exe builds/links a separate exe without killing running games.
# Compile every runtime object build/xcde.exe links (build/rt/*.o, build/nvn/*.o), then link it (scripts/link_gfx.sh).
#   scripts/build_rt_gfx.sh            # all objects
#   scripts/build_rt_gfx.sh kernel hle/movie nvn/vulkan/exec   # only these (paths under runtime/, no .c)
# A selective build still regenerates build/inc/shader_sig.h and rebuilds nvn/vulkan/precompile_sig: a new executable
# must never carry a stale shader fingerprint (the precompile would consider the cache current after a translator edit).
# The game objects (build/obj) come from scripts/build_boot.sh. The window build of main_boot gets -DXCDE_GFX.
cd "$(dirname "$0")/.."
Z=".venv/Scripts/python -m ziglang cc"
CF="-O1 -march=x86_64_v2 -fno-strict-aliasing -fvisibility=hidden -Iruntime -Iruntime/nvn -Ithird_party -Ibuild/inc -I/c/msys64/ucrt64/include -w"
RT="loader dispatch kernel ipc fnprof log platform/windows services/fs services/romfs_virtual services/game_files services/am services/acc services/time
    services/hid_set services/kbicons services/misc services/audio services/hwopus hle/heaps hle/pl hle/vi hle/nvn_boot hle/fibers hle/input hle/party hle/dpad_shortcuts
    hle/bindings hle/movie hle/framepace hle/foliage_distance hle/foliage_pool hle/graphics hle/cheats_options hle/cheats_combat hle/cheats_rewards hle/cheats_enemy_health hle/overflow_stash hle/title_exit hle/system_exit hle/desktop_exit_caption hle/expanded_saves hle/expanded_save_scan hle/quickstep_native hle/quickstep_picker hle/quickstep_save hle/quickstep_slot hle/quickstep_stats hle/quickstep_stats_ui hle/quickstep_ui_memory hle/collision_bvh hle/achievements host/rl_achievements_sdk host/stubs host/settings_ini host/gamelib_static host/main_boot diag/diag diag/sampler diag/watchdog
    diag/crashdump"
NVN="astc cmdbuf formats maxwell/translate objects output_scale smaa_data tegra vulkan/device vulkan/exec vulkan/post vulkan/vkq vulkan/precompile vulkan/precompile_sig vulkan/prompt_swap vulkan/tex_override vulkan/shaders vulkan/textures vulkan/temporal vulkan/fsr4"
mkdir -p build/rt build/nvn build/inc
want="$*"
pick() { [ -z "$want" ] || [[ " $want " == *" $1 "* ]]; }
fail=0
# [XCDE] T282 review: regenerate the shader-precompile fingerprint on every build, including the selective builds above
# (`scripts/build_rt_gfx.sh nvn/maxwell/translate` + relink). A stale precompile_sig.o would claim the shader cache is
# current after a translator edit; the old exe-size stamp caught that.
.venv/Scripts/python tools/build/shader_sig.py --out build/inc/shader_sig.h || fail=1
.venv/Scripts/python tools/build/gen_ui_strings.py translations/ui/strings.tsv --split-dir build/translations/ui || fail=1  # [XCDE] runtime UI locale files
for f in $RT; do
  pick "$f" || continue
  o=build/rt/$(echo $f | tr / _).o; extra=""
  [ "$f" = hle/party ] && extra="-DXCDE_GFX"
  [ "$f" = host/main_boot ] && { o=build/rt/host_main_boot_gfx.o; extra="-DXCDE_GFX"; }
  case "$f" in kernel|platform/windows|hle/collision_bvh) extra="$extra -O2" ;; esac
  # [XCDE] Recomp Achievements: the vendored SDK's include paths (third_party/rl_achievements/README.md)
  [ "$f" = host/rl_achievements_sdk ] && extra="$extra -Ithird_party/rl_achievements/sdk/include -Ithird_party/rl_achievements/sdk/third_party/rcheevos/include -Ithird_party/rl_achievements/sdk/third_party/rcheevos/src -Ithird_party/rl_achievements/sdk/third_party/cjson"
  $Z -c runtime/$f.c -o $o.$$.tmp $CF -DGAMELIB_ID='"dev"' $extra && mv -f $o.$$.tmp $o || { echo "FAIL $f"; fail=1; }  # (tmp + rename: a parallel link never reads half an object)
done
for f in $NVN; do
  # [XCDE] T282 review: compile the fingerprint unit even when no shader source was selected, so a selective build always
  # links a current XCDE_SHADER_SIG (see above).
  [ "$f" = vulkan/precompile_sig ] || pick "nvn/$f" || continue
  extra=""
  case "$f" in cmdbuf|objects|vulkan/device|vulkan/exec|vulkan/post|vulkan/temporal|vulkan/textures|vulkan/vkq) extra="-O2" ;; esac
  if [ "$f" = smaa_data ]; then  # [XCDE] the SMAA reference shader (third_party/smaa, MIT) as a C string
    mkdir -p build/inc
    .venv/Scripts/python tools/build/gen_smaa_inc.py third_party/smaa/SMAA.hlsl build/inc/smaa_hlsl.inc || fail=1
    extra="-Ibuild/inc -Ithird_party/smaa/Textures"
  fi
  if [ "$f" = vulkan/precompile_sig ]; then  # [XCDE] T282: the shader precompile fingerprint (generated above)
    extra="-Ibuild/inc"
  fi
  if [ "$f" = vulkan/exec ]; then  # [XCDE] T285: the HDR LUT shader (tools/hdr) as a C string; without it HDR has no grade
    mkdir -p build/inc
    .venv/Scripts/python tools/build/gen_smaa_inc.py tools/hdr/72c28b6200_fs.glsl build/inc/hdr_lut.inc || fail=1
    extra="$extra -Ibuild/inc"
  fi
  o=build/nvn/nvn_$(echo $f | tr / _).o
  $Z -c runtime/nvn/$f.c -o $o.$$.tmp $CF -DGAMELIB_ID='"dev"' $extra && mv -f $o.$$.tmp $o || { echo "FAIL nvn/$f"; fail=1; }
done
# [XCDE] In-game settings overlay (F1): Dear ImGui + its Vulkan backend (third_party/imgui, MIT) and runtime/ui/menu_vk.cpp
# (replaces the menu stub object)
# [XCDE] Zig's C++ standard library ships its own C headers (string.h, math.h, ...). They have to be found before the
# MSYS2 CRT headers, or libc++ mixes two libc header sets and fails to compile; -idirafter still finds SDL3/Vulkan/VMA.
if pick ui/menu; then
  I=third_party/imgui
  for f in $I/imgui.cpp $I/imgui_draw.cpp $I/imgui_tables.cpp $I/imgui_widgets.cpp $I/backends/imgui_impl_vulkan.cpp \
           runtime/nvn/vulkan/imgui_glue.cpp runtime/ui/menu_vk.cpp; do
    .venv/Scripts/python -m ziglang c++ -c $f -o build/nvn/ui_$(basename ${f%.cpp}).o -std=c++17 -O1 -march=x86_64_v2 \
      -fvisibility=hidden -Iruntime -Iruntime/nvn -Iruntime/nvn/vulkan -Ibuild/inc -I$I -I$I/backends -idirafter /c/msys64/ucrt64/include -w \
      || { echo "FAIL $f"; fail=1; }
  done
fi
# [XCDE] NVIDIA DLSS through Streamline (C++ headers, third_party/streamline, MIT)
if pick nvn/vulkan/dlss; then
  .venv/Scripts/python -m ziglang c++ -c runtime/nvn/vulkan/dlss.cpp -o build/nvn/nvn_vulkan_dlss.o -std=c++17     -O1 -march=x86_64_v2 -fvisibility=hidden -Iruntime -Iruntime/nvn -Ibuild/inc -Ithird_party/streamline/include -idirafter /c/msys64/ucrt64/include -w     || { echo "FAIL nvn/vulkan/dlss"; fail=1; }
fi
# [XCDE] Vulkan Memory Allocator (header-only, MSYS2 vulkan-memory-allocator) and the path helpers: built here with the
# same baseline CPU as everything else. (Built by hand before: vma.o carried AVX-512 from the build PC's CPU, so the
# game would stop with an illegal instruction on CPUs without it.)
if pick nvn/vulkan/vma; then
  .venv/Scripts/python -m ziglang c++ -c runtime/nvn/vulkan/vma.cpp -o build/nvn/vma.o -std=c++17 -O2 -march=x86_64_v2 -fvisibility=hidden -idirafter /c/msys64/ucrt64/include -w || { echo "FAIL nvn/vulkan/vma"; fail=1; }
fi
if pick paths; then
  $Z -c runtime/paths.c -o build/nvn/paths.o $CF -DGAMELIB_ID='"dev"' || { echo "FAIL paths"; fail=1; }
fi
[ $fail = 0 ] || exit 1
[ -n "$XCDE_EXE" ] || taskkill //F //IM xcde.exe >/dev/null 2>&1
scripts/link_gfx.sh && scripts/copy_upscaler_dlls.sh
