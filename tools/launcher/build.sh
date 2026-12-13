#!/usr/bin/env bash
# Build the launcher: build/xcde_launcher.exe (SDL3 + Dear ImGui, SDL renderer). Run that exe directly.
cd "$(dirname "$0")/../.."
Z=".venv/Scripts/python -m ziglang c++"
I=third_party/imgui
M=/c/msys64/ucrt64
mkdir -p build/launcher build/inc
.venv/Scripts/python tools/build/gen_ui_strings.py translations/ui/strings.tsv --split-dir build/translations/ui || exit 1  # [XCDE] runtime UI locale files
for f in $I/imgui.cpp $I/imgui_draw.cpp $I/imgui_tables.cpp $I/imgui_widgets.cpp $I/backends/imgui_impl_sdl3.cpp \
         $I/backends/imgui_impl_sdlrenderer3.cpp tools/launcher/launcher.cpp; do
  o=build/launcher/$(basename ${f%.cpp}).o
  # T248: shared runtime headers also affect the launcher; always rebuild its translation unit.
  [ "$f" = tools/launcher/launcher.cpp ] || [ "$f" -nt "$o" ] || [ ! -f "$o" ] || continue
  $Z -c $f -o $o -O2 -march=x86_64_v2 -std=c++17 "-DMONADO_VERSION=\"${MONADO_VERSION:-dev}\"" -I$I -I$I/backends -Ibuild/inc -idirafter $M/include -w || exit 1
done
ICON_OBJ=build/launcher/monado_icon.o
[ -f "$ICON_OBJ" ] && [ "$ICON_OBJ" -nt packaging/windows/monado.ico ] && [ "$ICON_OBJ" -nt tools/build/ico_to_coff.py ] || \
  .venv/Scripts/python tools/build/ico_to_coff.py packaging/windows/monado.ico "$ICON_OBJ" || exit 1
$Z -o build/xcde_launcher.exe build/launcher/*.o $M/lib/libSDL3.dll.a $M/lib/libvulkan-1.dll.a -march=x86_64_v2 -Wl,--subsystem,windows -static-libstdc++ 2> build/launcher/link.err
rc=$?; [ $rc = 0 ] || { cat build/launcher/link.err | head -20; exit $rc; }
# Standalone start (no wrapper putting MSYS2 on PATH): the Windows loader searches the exe's own folder first,
# so its whole non-system DLL closure must sit beside it in build/, or double-clicking it fails silently.
.venv/Scripts/python -X utf8 tools/launcher/copy_runtime_dlls.py build/xcde_launcher.exe "$M/bin" build || exit 1
