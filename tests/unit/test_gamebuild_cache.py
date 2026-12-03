"""Regression tests for the first-start gamebuild caches."""
import ctypes
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from tests.unit.test_gamebuild_progress import gb  # imports the builder without requiring the lifter dependencies

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/build'))
import game_id  # pyright: ignore[reportMissingImports]

CLANG = shutil.which('clang') or ''


class GamebuildCacheTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.resources = self.root / 'resources'
        self.out = self.root / 'out'
        self.dump = self.root / 'dump'
        self.write(self.dump / 'exefs/main', 'test')
        self.write(self.dump / 'exefs/sdk', 'test')
        self.write(self.resources / 'gamelib-id.txt', 'v1\n')
        self.write(self.resources / 'compiler/cc', 'fixture')
        self.link = {'compiler': 'compiler/cc', 'compile': ['-fPIC'], 'library': 'lasgame.so'}

    def write(self, file, text):
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(text, encoding='utf-8')
        return file

    def same_size_edit(self, file, text):
        st = file.stat()
        self.write(file, text)
        # Compare on-disk sizes: Windows text writes translate LF to CRLF.
        self.assertEqual(st.st_size, file.stat().st_size)
        os.utime(file, ns=(st.st_atime_ns, st.st_mtime_ns))

    def fingerprint(self):
        return gb.fingerprint(self.dump, self.resources, self.link)

    def test_outer_fingerprint_detects_same_size_input_changes(self):
        self.link.update(link_files=['imports.a'], pgo='pgo/profile', lib_dir='compiler/lib')
        for path in ('imports.a', 'crt/start.o', 'pgo/profile', 'compiler/cc', 'compiler/lib/header.h',
                     'entry/gamelib_entry.c', 'include/cpu.h', 'games/patches.py', '../dump/exefs/main'):
            with self.subTest(path=path):
                file = self.write(self.resources / path, 'old')
                before = self.fingerprint()
                self.same_size_edit(file, 'new')
                self.assertNotEqual(before, self.fingerprint())

    def test_package_fingerprint_streams_exact_module_bytes(self):
        path = self.root / 'modules.nup'
        main = b'x' * (1024 * 1024 + 3)
        sdk = b'sdk'
        path.write_bytes(b'prefix' + main + sdk)
        package = object.__new__(gb.nup.NupPackage)
        package.path = path
        package.offsets = [6, 6 + len(main)]
        package.sizes = [len(main), len(sdk)]
        (self.dump / 'exefs/main').write_bytes(main)
        (self.dump / 'exefs/sdk').write_bytes(sdk)
        expected = self.fingerprint()
        with patch.object(package, 'find', side_effect={'exefs/main': 0, 'exefs/sdk': 1}.get):
            self.assertEqual([len(block) for block in package.iter_file('exefs/main')], [1024 * 1024, 3])
            with patch.object(gb, 'nup_package', return_value=package):
                self.assertEqual(expected, self.fingerprint())
                path.write_bytes(b'prefix' + main)
                with self.assertRaisesRegex(gb.nup.NupError, 'short read of exefs/sdk'):
                    self.fingerprint()

    def test_outer_cache_requires_current_matching_sidecar(self):
        library = self.write(self.out / self.link['library'], 'library')
        sidecar = library.with_name(library.name + '.id')
        self.write(self.out / 'build.json', json.dumps({'fingerprint': self.fingerprint()}))
        self.write(self.resources / 'link.json', json.dumps(self.link))
        args = ['--root', str(self.dump), '--resources', str(self.resources), '--out', str(self.out), '--dry-run']
        for id_text in (None, 'wrong\n', 'v1\n'):
            with self.subTest(id_text=id_text), patch.object(gb, 'validate') as validate:
                if id_text is not None:
                    self.write(sidecar, id_text)
                self.assertEqual(gb.main(args), 0)
                self.assertEqual(validate.called, id_text != 'v1\n')

    @unittest.skipUnless(sys.platform.startswith('linux') and CLANG, 'requires Linux Clang')
    def test_unit_cache_revalidates_inputs_and_force_bypasses_hit(self):
        self.link['compiler'] = CLANG
        src = self.write(self.out / 'generated/main/main_000.c', '#include "helper.h"\nint guest(void) { return HELPER+0; }\n')
        hdr = self.write(self.resources / 'include/helper.h', '#define HELPER 1\n')

        def build(index, *, force=False):
            with patch.object(gb, 'local_isa_flags', return_value=[]), (self.out / 'calls.log').open('w+') as log:
                kwargs = {'force': True} if force else {}
                units = gb.compile_units(self.resources, self.out, self.link, 1, log, **kwargs)
                log.seek(0)
                compiled = 'compile main/main_000.c:' in log.read()
            library = self.root / f'guest-{index}.so'
            subprocess.run([CLANG, '-shared', str(units[0][2]), '-o', str(library)], check=True)
            return ctypes.CDLL(str(library)).guest(), compiled

        self.assertEqual(build(0), (1, True))
        self.assertEqual(build(1), (1, False))
        self.same_size_edit(hdr, '#define HELPER 2\n')
        self.assertEqual(build(2), (2, True))
        self.same_size_edit(src, src.read_text().replace('HELPER+0', 'HELPER+3'))
        self.assertEqual(build(3), (5, True))
        self.assertEqual(build(4, force=True), (5, True))

    def test_profile_flag_uses_current_bytes_at_same_path(self):
        self.link['pgo'] = 'profile'
        file = self.write(self.resources / 'profile', 'old')
        before = gb.pgo_flags(self.resources, self.link)
        self.same_size_edit(file, 'new')
        self.assertNotEqual(before, gb.pgo_flags(self.resources, self.link))

    def test_gamelib_id_includes_staged_abi_header(self):
        for path in game_id.sources():
            self.write(self.root / path, 'fixture')
        abi = self.write(self.root / 'runtime/gamelib.h', '#define GAMELIB_ABI 1\n')
        with patch.object(game_id, 'ROOT', self.root):
            before = game_id.fingerprint()
            self.same_size_edit(abi, '#define GAMELIB_ABI 2\n')
            self.assertNotEqual(before, game_id.fingerprint())

    def test_cmake_watches_fingerprint_inputs_and_new_lifter_files(self):
        out = subprocess.check_output([sys.executable, str(ROOT / 'tools/build/game_id.py'), '--sources'], text=True)
        self.assertEqual(out.splitlines(), game_id.sources())
        cmake = (ROOT / 'CMakeLists.txt').read_text(encoding='utf-8')
        release = cmake[cmake.index('list(APPEND RT_UNITS gamelib)'):cmake.index('message(STATUS "release runtime')]
        self.assertIn('CMAKE_CONFIGURE_DEPENDS', release)
        self.assertRegex(release, r'(?s)GLOB.*CONFIGURE_DEPENDS.*tools/lifter/\*\.py')

    def test_cmake_recomputes_embedded_profile_digest_on_replacement(self):
        cmake = (ROOT / 'CMakeLists.txt').read_text(encoding='utf-8')
        pgo = cmake[cmake.index('elseif(MONADO_PGO)'):cmake.index('if(MONADO_PGO AND MONADO_OPT')]
        self.assertIn('CMAKE_CONFIGURE_DEPENDS "${MONADO_PGO_FILE}"', pgo)
