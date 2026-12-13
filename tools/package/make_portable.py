#!/usr/bin/env python3
"""Monado: build a self-contained, movable game folder.

    python tools/package/make_portable.py <out dir> [--no-saves] [--no-game] [--msys <ucrt64 bin dir>] [--bundle-vulkan]

The result runs from anywhere (another drive, another PC, a USB disk): no MSYS2, no Git, no Python needed.
It holds build/xcde.exe, build/xcde_launcher.exe, every non-system DLL they need (found by reading the PE import
tables, recursively, so it does not depend on `ldd`), the Visual C++ runtime the vendor DLLs import (msvcp140.dll /
vcruntime140*.dll: not part of Windows, shipped beside the application as Microsoft's redistributable allows),
targets/ (a REAL copy of exefs + romfs, even if your targets/ is a link), data/, mods/, xcde.ini / xcde_env.ini,
save/, "Limpiar Monado.bat" (portable packages only) and a copy of the launcher at the top as
Monado.exe (double-click that; build\xcde_launcher.exe is the same program).

NOT copied: cache/ (shader caches are rebuilt on each PC by the launcher's "Precompile shaders"; --with-cache
copies the portable part). targets/ is copied as real files and verified (no links to your original folder).

The folder contains the game: it is for your own use. Do not share it (Constitution art. I).

--release instead packages a runtime built with CMake -DMONADO_RELEASE=ON: NO game code, no game files, no saves,
settings, caches or mods, so it can be published. The launcher builds the game code once from the player's own
targets/ with the packaged builder (build/gamebuild: tools/gamebuild/gamebuild_stage.py + tools/gamebuild/freeze_gamebuild.py). The
result is checked with tools/package/package_guard.py.
Only the standard library is used.
"""
import argparse
from bundle_subtitles import bundle_subtitles
from bundle_ui_locales import bundle_ui_locales
import glob
import os
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))

# Windows' own loader (System32) supplies these; bundling a copy can only cause mismatches.
SYSTEM_PREFIXES = ('api-ms-win-', 'ext-ms-win-')
ALWAYS_SYSTEM = {'kernel32.dll', 'user32.dll', 'gdi32.dll', 'advapi32.dll', 'shell32.dll', 'ole32.dll', 'oleaut32.dll',
                 'ntdll.dll', 'ws2_32.dll', 'winmm.dll', 'imm32.dll', 'version.dll', 'setupapi.dll', 'shlwapi.dll',
                 'comdlg32.dll', 'comctl32.dll', 'dbghelp.dll', 'bcrypt.dll', 'crypt32.dll', 'secur32.dll',
                 'userenv.dll', 'dwmapi.dll', 'hid.dll', 'cfgmgr32.dll', 'psapi.dll', 'iphlpapi.dll', 'msvcrt.dll',
                 'ucrtbase.dll', 'shcore.dll', 'mmdevapi.dll', 'avrt.dll', 'dxgi.dll', 'd3d11.dll', 'd3d12.dll',
                 'dwrite.dll', 'uxtheme.dll', 'wininet.dll', 'winhttp.dll', 'mfplat.dll', 'powrprof.dll', 'rpcrt4.dll',
                 'opengl32.dll', 'glu32.dll', 'combase.dll', 'wldap32.dll', 'normaliz.dll', 'ncrypt.dll'}

# The Visual C++ 2015-2022 runtime is NOT part of Windows: it comes with Microsoft's redistributable. Its DLLs may
# travel beside the application (app-local deployment) and they must: amd_fidelityfx_vk.dll imports msvcp140.dll and
# vcruntime140*.dll, so without them FSR 3 fails to load (ERROR_MOD_NOT_FOUND) on a PC that never installed the
# redistributable. Unlike the Windows DLLs in ALWAYS_SYSTEM, these are looked up and copied into the package.
MSVC_RUNTIME_PREFIXES = ('msvcp140', 'vcruntime140', 'concrt140')


def is_msvc_runtime(name):
    return name.lower().startswith(MSVC_RUNTIME_PREFIXES)


# ---------------------------------------------------------------- PE import tables (no dependencies)
def pe_imports(path):
    """Names of the DLLs a PE file imports (normal + delay-load). Returns [] for anything that is not a PE."""
    try:
        with open(path, 'rb') as f:
            data = f.read()
    except OSError:
        return []
    if len(data) < 0x40 or data[:2] != b'MZ':
        return []
    pe = struct.unpack_from('<I', data, 0x3C)[0]
    if pe + 24 > len(data) or data[pe:pe + 4] != b'PE\0\0':
        return []
    nsec, = struct.unpack_from('<H', data, pe + 6)
    opt_size, = struct.unpack_from('<H', data, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from('<H', data, opt)
    dirs = opt + (112 if magic == 0x20B else 96)
    sec = opt + opt_size
    sections = []
    for i in range(nsec):
        vsize, vaddr, rawsize, rawptr = struct.unpack_from('<IIII', data, sec + i * 40 + 8)
        sections.append((vaddr, max(vsize, rawsize), rawptr))

    def off(rva):
        for va, size, raw in sections:
            if va <= rva < va + size:
                return raw + (rva - va)
        return None

    def cstr(o):
        e = data.find(b'\0', o)
        return data[o:e].decode('ascii', 'replace') if e > o else ''

    names = []
    imp_rva, imp_size = struct.unpack_from('<II', data, dirs + 8)  # directory 1: import
    o = off(imp_rva) if imp_rva else None
    while o is not None and o + 20 <= len(data):
        fields = struct.unpack_from('<5I', data, o)
        if not any(fields):
            break
        n = off(fields[3])
        if n is not None:
            names.append(cstr(n))
        o += 20
    if dirs + 13 * 8 + 8 <= len(data):
        d_rva, d_size = struct.unpack_from('<II', data, dirs + 13 * 8)  # directory 13: delay-load import
        o = off(d_rva) if d_rva else None
        while o is not None and o + 32 <= len(data):
            attrs, name_rva = struct.unpack_from('<II', data, o)
            if not attrs and not name_rva:
                break
            n = off(name_rva) if attrs & 1 else None
            if n is not None:
                names.append(cstr(n))
            o += 32
    return [n for n in names if n]


def is_system(name):
    low = name.lower()
    return low in ALWAYS_SYSTEM or low.startswith(SYSTEM_PREFIXES)


def find_msys_bin(cli):
    cands = [cli, os.environ.get('MSYS_UCRT64_BIN'), r'C:\msys64\ucrt64\bin']
    for c in cands:
        if c and os.path.isdir(c):
            return c
    return None


def find_msvc_runtime_dirs():
    """Folders with the x64 VC++ 2015-2022 runtime: the Visual Studio redist tree, then System32.

    VCToolsRedistDir is set in a VS developer prompt; the globs cover a normal install (e.g.
    ...\\2022\\Community\\VC\\Redist\\MSVC\\14.40.*\\x64\\Microsoft.VC143.CRT). System32 is the fallback for machines
    where the redistributable is installed but the VS tree is not (CI, build PCs)."""
    dirs = []
    env = os.environ.get('VCToolsRedistDir')
    if env:
        dirs += sorted(glob.glob(os.path.join(env, 'x64', 'Microsoft.VC*.CRT')))
    for root in (r'C:\Program Files\Microsoft Visual Studio', r'C:\Program Files (x86)\Microsoft Visual Studio'):
        dirs += sorted(glob.glob(os.path.join(root, '*', '*', 'VC', 'Redist', 'MSVC', '*', 'x64', 'Microsoft.VC*.CRT')))
    dirs.append(os.path.join(os.environ.get('SystemRoot', r'C:\Windows'), 'System32'))
    return [d for d in dirs if os.path.isdir(d)]


def collect_dlls(exes, search_dirs, skip, fallback_dirs=(), allow_fallback=None):
    """Transitive closure of the non-system DLLs `exes` import. -> ({lowname: path}, [missing names])

    A name not found in `search_dirs` is taken from `fallback_dirs` when `allow_fallback(name)` approves it: the MSVC
    runtime, which is copied into the package instead of being left to the Windows install."""
    def find(dirs, low):
        return next((os.path.join(d, n) for d in dirs if os.path.isdir(d)
                     for n in os.listdir(d) if n.lower() == low), None)

    found, missing, todo = {}, set(), list(exes)
    seen = set()
    while todo:
        cur = todo.pop()
        for name in pe_imports(cur):
            low = name.lower()
            if low in seen or is_system(low):
                continue
            seen.add(low)
            if low in skip:
                continue
            hit = find(search_dirs, low)
            if not hit and allow_fallback and allow_fallback(low):
                hit = find(fallback_dirs, low)
            if hit:
                found[low] = hit
                todo.append(hit)
            elif not os.path.exists(os.path.join(os.environ.get('SystemRoot', r'C:\Windows'), 'System32', name)):
                missing.add(name)
    return found, sorted(missing)


# ---------------------------------------------------------------- copying
def is_link(p):
    return os.path.islink(p) or (hasattr(os.path, 'isjunction') and os.path.isjunction(p))


def drop_link(p):
    """Remove a link / junction WITHOUT touching what it points to (a previous run may have left one)."""
    if is_link(p):
        try:
            os.rmdir(p)
        except OSError:
            os.unlink(p)


def copy_tree(src, dst, desc):
    src = os.path.realpath(src)  # a junction / symlink -> the real folder
    if not os.path.isdir(src):
        return False
    drop_link(dst)  # never copy "through" a link into the original files
    os.makedirs(dst, exist_ok=True)
    print(f'  {desc} ...', flush=True)
    if os.name == 'nt' and shutil.which('robocopy'):
        # robocopy: fast, skips what is already there (same size + time), so a second run only copies what changed
        r = subprocess.run(['robocopy', src, dst, '/E', '/NFL', '/NDL', '/NJH', '/NP', '/R:1', '/W:1'],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
        if r.returncode >= 8:
            sys.exit(f'robocopy failed copying {src} (code {r.returncode}). Is there enough free space?\n' + r.stdout[-1500:])
        return True
    shutil.copytree(src, dst, dirs_exist_ok=True)
    return True


def stats(root, follow):
    n = size = 0
    for dp, _, fs in os.walk(root, followlinks=follow):
        for f in fs:
            try:
                size += os.path.getsize(os.path.join(dp, f))
                n += 1
            except OSError:
                pass
    return n, size


def copy_game(out):
    """targets/ -> out/targets as REAL files (targets/exefs and targets/romfs are usually links to your own dump)."""
    # the SOURCE must really hold the game, otherwise "0 files == 0 files" would look fine
    for name, need in (('exefs', 3), ('romfs', 1000)):
        real = os.path.realpath(os.path.join('targets', name))
        n, b = stats(real, True)
        print(f'  source targets/{name}: {real}  ({n} files, {b / 2**30:.2f} GiB)')
        if n < need or (name == 'exefs' and not os.path.isfile(os.path.join(real, 'main'))):
            sys.exit(f'targets/{name} does not hold the game files (found {n} files at {real}).\n'
                     'The link is probably broken or points to a folder that moved/was unplugged.\n'
                     'Run "Build Monado.bat" and pick the folder with exefs and romfs again '
                     '(tools\\setup_game_files.ps1), then try again.')
    dst_root = os.path.join(out, 'targets')
    drop_link(dst_root)
    os.makedirs(dst_root, exist_ok=True)
    for name in sorted(os.listdir('targets')):
        src = os.path.join('targets', name)
        if os.path.isdir(os.path.realpath(src)):
            copy_tree(src, os.path.join(dst_root, name), f'targets/{name} (real copy of the game files)')
        elif os.path.isfile(src):
            shutil.copy2(src, os.path.join(dst_root, name))
    # verify: no links left behind, and the same number of files / bytes as the source
    left = [os.path.join(dp, d) for dp, ds, _ in os.walk(dst_root) for d in ds if is_link(os.path.join(dp, d))]
    if left:
        sys.exit('The copy still contains links (it would depend on the original folder): ' + ', '.join(left[:3]))
    n_src, b_src = stats('targets', True)
    n_dst, b_dst = stats(dst_root, False)
    if (n_src, b_src) != (n_dst, b_dst):
        sys.exit(f'The game copy is incomplete: source {n_src} files / {b_src} bytes, copy {n_dst} files / {b_dst} bytes.')
    print(f'  Game files verified: {n_dst} files, {b_dst / 2**30:.1f} GiB, all real (no links).')


def tree_size(path):
    return stats(path, True)[1]


def copy_launcher_manifest(out):
    """recomplauncher.json goes at the top of a published package (next to build/ and data/), as it is in the
    repository. It carries no version: RecompLauncher runs the prepare step again after every new release by itself,
    and the builder is a fast no-op when the game-code id and the dump have not changed (tools/gamebuild/gamebuild.py).
    (An unknown prepare.version made the file fail RecompLauncher's schema.)"""
    shutil.copyfile(os.path.join(REPO, 'recomplauncher.json'), os.path.join(out, 'recomplauncher.json'))


# The project's own licence and notices travel with every package (MIT: "the above copyright notice and this permission
# notice shall be included in all copies"; NOTICE.md carries the LASRecomp and Monado II attribution).
LEGAL_FILES = ('LICENSE', 'NOTICE.md')


def copy_legal(out):
    """LICENSE and NOTICE.md at the top of the package, unchanged."""
    for name in LEGAL_FILES:
        shutil.copyfile(os.path.join(REPO, name), os.path.join(out, name))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('out', help='destination folder (created if needed)')
    ap.add_argument('--no-saves', action='store_true', help='do not copy save/')
    ap.add_argument('--no-game', action='store_true', help='do not copy targets/ (exefs + romfs)')
    ap.add_argument('--with-cache', action='store_true',
                    help='also copy cache/spirv and cache/variants.bin (by default NO cache is copied: it is rebuilt on each PC)')
    ap.add_argument('--msys', help=r'MSYS2 UCRT64 bin folder (default C:\msys64\ucrt64\bin)')
    ap.add_argument('--release', action='store_true',
                    help='publishable package: runtime without game code + the first-start builder (implies --no-game '
                         '--no-saves; no xcde.ini, mods or cache)')
    ap.add_argument('--bundle-vulkan', action='store_true',
                    help='also copy MSYS2\'s vulkan-1.dll (by default the GPU driver\'s own loader is used)')
    a = ap.parse_args()
    if a.release:
        a.no_game = a.no_saves = True
        a.with_cache = False

    os.chdir(REPO)
    out = os.path.abspath(a.out)
    if os.path.realpath(out) == os.path.realpath(REPO) or os.path.realpath(out).startswith(os.path.realpath(REPO) + os.sep):
        sys.exit('The destination must be outside the repository folder.')
    exes = [p for p in ('build/xcde.exe', 'build/xcde_launcher.exe')]
    if not a.release and os.path.isfile('build/xcde_save_editor.exe'):
        exes.append('build/xcde_save_editor.exe')  # (the standalone save editor: dev builds only, never in a release package)
    for e in exes:
        if not os.path.isfile(e):
            sys.exit(f'{e} not found. Build first ("Build Monado.bat").')
    if not a.no_game and not os.path.isdir('targets/exefs'):
        sys.exit('targets/exefs not found (your game files). Run "Build Monado.bat" first, or use --no-game.')

    if a.release:
        for name in ('link.json', 'gamelib-id.txt', 'monado-gamebuild.exe', 'xcde_imports.a'):
            if not os.path.isfile(os.path.join('build', 'gamebuild', name)):
                sys.exit(f'build/gamebuild/{name} not found: stage the builder (tools/gamebuild/gamebuild_stage.py --platform windows '
                         '--link-file xcde_imports.a), build with CMake -DMONADO_RELEASE=ON, then tools/gamebuild/freeze_gamebuild.py')

    msys = find_msys_bin(a.msys)
    msvc = find_msvc_runtime_dirs()
    build_dlls = [os.path.join('build', f) for f in os.listdir('build') if f.lower().endswith('.dll')]
    search = [d for d in (msys, 'build') if d]
    skip = set() if a.bundle_vulkan else {'vulkan-1.dll'}
    found, missing = collect_dlls(exes + build_dlls, search, skip, msvc, is_msvc_runtime)
    if missing and not msys:
        sys.exit(f'MSYS2 not found (looked in C:\\msys64\\ucrt64\\bin) and these DLLs are not in build\\: {", ".join(missing)}\n'
                 'Pass --msys <folder with the DLLs>.')
    runtime_missing = [n for n in missing if is_msvc_runtime(n)]
    if a.release and runtime_missing:
        sys.exit('Release package needs the x64 VC++ 2015-2022 runtime on this machine (' + ', '.join(runtime_missing) +
                 '), but it was not found in the Visual Studio redist folder or System32: amd_fidelityfx_vk.dll (FSR 3) '
                 'imports it. Install the Microsoft Visual C++ 2015-2022 x64 redistributable, or run this from an "x64 '
                 'Native Tools Command Prompt for VS". Bundling it now would otherwise publish a package whose FSR 3 '
                 'silently fails to load on a clean PC (ERROR_MOD_NOT_FOUND).')

    if not a.no_game:
        need = tree_size('targets')
        os.makedirs(out, exist_ok=True)
        free = shutil.disk_usage(out).free
        print(f'Game files: {need / 2**30:.1f} GiB; free at destination: {free / 2**30:.1f} GiB')
        if free < need + 2**30:
            sys.exit('Not enough free space at the destination.')

    print(f'Packaging into {out}')
    os.makedirs(os.path.join(out, 'build'), exist_ok=True)
    copy_legal(out)
    for e in exes:
        if a.release and os.path.basename(e) == 'xcde_launcher.exe':
            continue  # (the release entry point is the top-level Monado.exe copy below)
        shutil.copy2(e, os.path.join(out, 'build', os.path.basename(e)))
    for d in build_dlls:  # DLSS / FSR 3 / FSR 4 (amd_fidelityfx_upscaler_vk.dll) / Reflex / SDL...: loaded by name at run time
        shutil.copy2(d, os.path.join(out, 'build', os.path.basename(d)))
    if os.path.isfile(os.path.join('build', 'fsr4-LICENSE-AMD-SDK.md')):
        shutil.copy2(os.path.join('build', 'fsr4-LICENSE-AMD-SDK.md'),
                     os.path.join(out, 'build', 'fsr4-LICENSE-AMD-SDK.md'))
    if os.path.isdir(os.path.join('build', 'dlss-licenses')):
        copy_tree(os.path.join('build', 'dlss-licenses'), os.path.join(out, 'build', 'dlss-licenses'), 'NVIDIA runtime licences/')
    if os.path.isfile(os.path.join('build', 'dlss-runtime.json')):
        shutil.copy2(os.path.join('build', 'dlss-runtime.json'), os.path.join(out, 'build', 'dlss-runtime.json'))
    for low, p in sorted(found.items()):
        dst = os.path.join(out, 'build', os.path.basename(p))
        if not os.path.exists(dst):
            shutil.copy2(p, dst)
    runtime = sorted(n for n in found if is_msvc_runtime(n))
    if runtime:
        print(f'  MSVC runtime bundled: {", ".join(runtime)} (from {os.path.dirname(found[runtime[0]])})')
    print(f'  {len(os.listdir(os.path.join(out, "build")))} files in build/ ({len(found)} DLLs found through the import tables)')

    # Top-level double-click entry point: a copy of the launcher as Monado.exe, with the DLLs IT needs beside
    # it (the loader searches the exe's own folder; the game's DLLs stay in build/). Launched from the top
    # folder, the launcher takes that folder as its root and finds build/xcde.exe by its beside-the-exe fallback.
    shutil.copy2('build/xcde_launcher.exe', os.path.join(out, 'Monado.exe'))
    launcher_found, _ = collect_dlls([os.path.join(out, 'Monado.exe')], search, skip, msvc, is_msvc_runtime)
    for low, p in sorted(launcher_found.items()):
        dst = os.path.join(out, os.path.basename(p))
        if not os.path.exists(dst):
            shutil.copy2(p, dst)

    if not a.no_game:
        copy_game(out)
    bundle_subtitles(os.path.join(HERE, "..", "..", "translations"), os.path.join(out, "build"))
    bundle_ui_locales(os.path.join(out, "translations", "ui"))  # (runtime-loaded UI locales, beside Monado.exe)
    if a.release:
        copy_tree(os.path.join('build', 'gamebuild'), os.path.join(out, 'build', 'gamebuild'), 'first-start game code builder/')
        copy_launcher_manifest(out)  # published packages only: its prepare step runs the builder above
        for leftover in ('obj', 'generated'):
            shutil.rmtree(os.path.join(out, 'build', 'gamebuild', leftover), ignore_errors=True)
        # A targets/ holding only this note: the folder the player has to fill, found where they look for it
        # (package_guard.py allows exactly that and nothing more). No game files are included.
        os.makedirs(os.path.join(out, 'targets'), exist_ok=True)
        with open(os.path.join(out, 'targets', 'README.txt'), 'w', newline='\r\n') as f:
            f.write('Copy the exefs and romfs folders of your own Xenoblade Chronicles: Definitive Edition 2.0.0\n'
                    'dump into THIS targets folder, so that targets\\exefs\\main and targets\\romfs exist.\n'
                    'Then start Monado.exe in the folder above: on first start the launcher builds the game\n'
                    'code from your files (a few minutes, once).\n')
        with open(os.path.join(out, 'README.txt'), 'w', newline='\r\n') as f:
            f.write('Start Monado.exe in this folder. First: copy the exefs and romfs folders of your own\n'
                    'Xenoblade Chronicles: Definitive Edition 2.0.0 dump into the targets folder next to this\n'
                    'file (see targets\\README.txt), so that targets\\exefs\\main and targets\\romfs exist. On\n'
                    'first start the launcher builds the game code from your files (a few minutes, once).\n'
                    'No game files or game code are included in this package.\n')
    copy_tree('data', os.path.join(out, 'data'), 'data/')
    if os.path.isdir('mods') and not a.release:
        copy_tree('mods', os.path.join(out, 'mods'), 'mods/')
    if a.with_cache:
        if os.path.isdir('cache/spirv'):
            copy_tree('cache/spirv', os.path.join(out, 'cache', 'spirv'), 'cache/spirv (shader cache)')
        if os.path.isfile('cache/variants.bin'):
            os.makedirs(os.path.join(out, 'cache'), exist_ok=True)
            shutil.copy2('cache/variants.bin', os.path.join(out, 'cache', 'variants.bin'))
    if not a.no_saves and os.path.isdir('save'):
        copy_tree('save', os.path.join(out, 'save'), 'save/')
    for settings in ('xcde.ini', 'xcde_env.ini'):  # (player settings: never in a release package)
        if os.path.isfile(settings) and not a.release:
            shutil.copy2(settings, os.path.join(out, settings))
    if not a.release:  # (a release download is not a folder being moved to another PC)
        shutil.copy2(os.path.join(REPO, 'Limpiar Monado.bat'), os.path.join(out, 'Limpiar Monado.bat'))

    # check: everything the copied programs import is beside them (build\, or the top folder for
    # Monado.exe) or a Windows system DLL
    build_programs = [os.path.join(out, 'build', 'xcde.exe')]
    if not a.release:
        build_programs.append(os.path.join(out, 'build', 'xcde_launcher.exe'))
    if not a.release and os.path.isfile(os.path.join(out, 'build', 'xcde_save_editor.exe')):
        build_programs.append(os.path.join(out, 'build', 'xcde_save_editor.exe'))
    got, still = collect_dlls(build_programs + [os.path.join(out, 'build', os.path.basename(d)) for d in build_dlls],
                              [os.path.join(out, 'build')], skip)
    _, still_root = collect_dlls([os.path.join(out, 'Monado.exe')], [out], skip)
    still = set(still) | set(still_root)
    unresolved = sorted(set(still))
    if unresolved:
        print('WARNING: not found in the portable folder (and not in System32): ' + ', '.join(unresolved))
        if any(is_msvc_runtime(n) for n in unresolved):
            print('  The MSVC runtime is not part of Windows: without it amd_fidelityfx_vk.dll (FSR 3) fails to load. '
                  'Install the x64 VC++ 2015-2022 redistributable on this PC and package again.')
    else:
        print('Check: every DLL the programs import is inside build\\ or comes with Windows.')
    if a.release:
        guard = subprocess.run([sys.executable, os.path.join(HERE, 'package_guard.py'), out])
        if guard.returncode != 0:
            sys.exit('package_guard: the package holds game or derived files (see above)')
        print('Release package: no game code or game files (checked with tools/package/package_guard.py).')
    print(f'\nDone. Move or copy the folder anywhere and start Monado.exe in it.\n{out}')
    print('First run on each PC: press "Precompile shaders" once in the launcher (a few minutes), then PLAY.')


if __name__ == '__main__':
    main()
