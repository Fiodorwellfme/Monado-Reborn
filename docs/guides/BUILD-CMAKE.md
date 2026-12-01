# CMake + Ninja build

`CMakeLists.txt` builds the same objects and executables as the shell scripts:
- Windows: `scripts/build_rt_gfx.sh`, `scripts/build_boot.sh`, `scripts/link_gfx.sh` and `tools/launcher/build.sh`
- Linux: `scripts/build_linux.sh` and `tools/launcher/build_linux.sh`

It uses the same compilers and flags. The scripts still work. This is an alternative while it proves itself.

What it adds:
- **Header tracking:** Ninja reads the compiler's dependency files. A change to `runtime/cpu.h`, `simd.h` or `simd_fp.h` recompiles every game chunk that includes it, which the scripts' timestamp check misses.
- **Generated fingerprint header:** `build/inc/shader_sig.h` ([XCDE] T282) comes from a custom command whose `OBJECT_DEPENDS` orders it before `precompile_sig.c`; Ninja and Makefile generators implement that, Visual Studio/Xcode do not (the presets and CI use Ninja).
- **Faster rebuilds:** everything compiles in parallel, and only what changed is rebuilt.
- **Fails early:** the build stops at the first compiler error and shows it.
- **One list per platform:** each runtime unit is listed once, in `RT_UNITS` / `NVN_UNITS`.
- **Editor support:** the presets write `compile_commands.json` for clangd and IDEs.

## Steps

The game code is generated first, as before:

```bash
python tools/build/gen_all.py --out generated     # Windows: .venv/Scripts/python; Linux: .venv/bin/python
```

CMake picks up the generated chunks by themselves, including chunks that appear or disappear after a generator change. Re-run `gen_all.py` after a new dump or patch change, then build.

### Windows (Git Bash or PowerShell)

`tools/setup/setup_windows.ps1` installs `cmake` and `ninja` into `.venv` next to `ziglang`.

```bash
export PATH="$PWD/.venv/Scripts:/c/msys64/ucrt64/bin:$PATH"
cmake --preset windows
cmake --build --preset windows
```

- **Output:** `build/xcde.exe` and `build/xcde_launcher.exe`. The FSR 3 / DLSS runtime DLLs are copied from `sdk/` when they are there, like `scripts/copy_upscaler_dlls.sh`.
- **Compiler:** zig cc / zig c++ from the `ziglang` package in `.venv` (`cmake/zig.cmake`). `-DZIG_EXECUTABLE=<zig>` uses another one.
- **Libraries:** taken from `C:/msys64/ucrt64`. Change that with `-DMSYS2_PREFIX=<prefix>`.
- **Close the game before building.** Unlike `scripts/build_rt_gfx.sh`, this build does not stop a running `xcde.exe`, so linking over it fails while it runs.

### Linux

The dependencies are listed in `docs/guides/LINUX.md`. Run with `VMA_INCLUDE_DIR` set if the Vulkan Memory Allocator header isn't installed system-wide.

```bash
cmake --preset linux        # system clang, like scripts/build_linux.sh
cmake --build --preset linux
```

- **Output:** `build/linux/monado` and `build/linux/monado-launcher`.
- **Upscaler components:** the optional native FSR 3 / FSR 4 Lite / Linux DLSS components are built through their own scripts, into the same folder as the game executable (`MONADO_OUT_DIR` when set, so an A/B build such as `build/zig-full/out` gets its own copies). Turn that off with `-DMONADO_NATIVE_FSR=OFF`.
- **zig instead of clang:** `cmake --preset linux-zig` uses the same zig as Windows, from `.venv/bin/python -m pip install ziglang`.

### Runtime only

`-DMONADO_RUNTIME_ONLY=ON` compiles the runtime without generated game code, like `scripts/build_linux.sh --runtime-only`. It's meant for CI and quick checks.

## Adding a source file

Add the unit to `RT_UNITS` (under `runtime/`) or `NVN_UNITS` (under `runtime/nvn/`) in `CMakeLists.txt`. While the scripts still exist, add it to them as well.

## Build directories

Configure and build files live in `build/cmake/<preset>/`. Deleting that folder forces a clean configure; the executables in `build/` and `build/linux/` stay where they are.

## Release packages (no game code)

`-DMONADO_RELEASE=ON` builds a runtime **without game code**. Instead of linking the recompiled game, it loads
`gamebuild/lasgame.so` (Linux) or `gamebuild/lasgame.dll` (Windows), which the launcher builds once on the player's PC
from their own dump. Nothing derived from the game is in the package, so it can be published.

The pieces:
- `tools/gamebuild/gamebuild.py`: the first-start builder. It lifts the code from the dump with `tools/lifter`, compiles it with a
  bundled `zig cc` at the same flags as a source build (`tools/build/game_id.py`), and links the library. It reports progress
  to the launcher and only rebuilds what changed.
- `tools/build/game_id.py`: the `GAMELIB_ID` fingerprint of the generator, guest headers and flags. The runtime and the library
  must carry the same one, or the library is rebuilt.
- `tools/gamebuild/gamebuild_stage.py`: copies the builder's inputs (headers, patches, profile, a trimmed zig) to
  `build/gamebuild/`.
- `tools/gamebuild/freeze_gamebuild.py`: turns the builder into one executable with PyInstaller, so players need no Python.
- `tools/package/make_appimage.py --release` and `tools/package/make_portable.py --release`: package it all, and refuse a tree that
  `tools/package/package_guard.py` flags.

Linux, by hand (the release workflow does the same):

```bash
python -m venv .venv && .venv/bin/pip install ziglang==0.17.1 capstone unicorn lz4 pyinstaller
.venv/bin/python tools/gamebuild/gamebuild_stage.py --dest build/gamebuild --platform linux
cmake --preset linux-zig -B build/cmake/release -DMONADO_RELEASE=ON && cmake --build build/cmake/release  # (as release.yml)
.venv/bin/python tools/gamebuild/freeze_gamebuild.py --python .venv/bin/python
python3 tools/package/make_appimage.py --release
```

On Windows, stage with `--platform windows --link-file xcde_imports.a` first (the game library links against the
executable's exports), use the `windows` preset, and package with `tools/package/make_portable.py <out> --release`. The package
also carries the x64 MSVC runtime (`msvcp140.dll`, `vcruntime140*.dll`) that `amd_fidelityfx_vk.dll` imports: the
packager takes it from the Visual Studio redist folder or `System32` and refuses `--release` when it is missing, so FSR 3
cannot silently fail to load on a PC without the VC++ redistributable.

`.github/workflows/release.yml` builds both packages with every upscaler: run it by hand, or push a `v*` tag for a
draft GitHub release. FSR 4 Lite's model files are not packaged (they are derived from AMD's SDK): without them the
runtime falls back to FSR 1.
