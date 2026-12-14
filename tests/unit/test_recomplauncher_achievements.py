"""RecompLauncher integration (docs/guides/RECOMPLAUNCHER.md): Recomp Achievements wiring in every build path and in
the award hook, the setup step's wrong-input line, the manifest's settings against the runtime's xcde.ini keys, the
Linux tarball, and the achievement-list draft tool (no game data: synthetic BDAT rows)."""
import contextlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools' / 'gamebuild'))
sys.path.insert(0, str(ROOT / 'tools' / 'achievements'))
_stub = 'gen' not in sys.modules  # (the lifter needs unicorn; these tests never lift)
if _stub:
    sys.modules['gen'] = types.ModuleType('gen')
import gamebuild as gb  # noqa: E402
if _stub:
    del sys.modules['gen']
import make_list  # noqa: E402


def text(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


CLANG = shutil.which('clang') or ''
# Loads the xcde.ini named on the command line and saves it again, as the game does (key bindings stubbed: SDL).
# A second argument applies that quality preset (QUALITY_*) first, as the preset menus do.
RESAVE_C = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include "settings.h"
#include "quality_policy.h"
void rt_logf(const char *fmt, ...) { (void)fmt; }
bool bind_settings_load(const char *key, const char *value) { (void)key; (void)value; return false; }
void bind_settings_save(FILE *f) { (void)f; }
void xcde_achievements_cheats(bool any_active) { (void)any_active; }
void voice_subtitles_set_enabled(bool enabled) { (void)enabled; }
int main(int argc, char **argv) {
    if (argc < 2 || setenv("XCDE_INI", argv[1], 1)) return 2;
    settings_load();
    if (argc > 2) xcde_quality_apply(&g_settings, atoi(argv[2]));
    settings_save();
    return 0;
}
'''
# The key bindings' own reader / writer (runtime/hle/bindings.c, needs SDL3): "key = value" lines from the file
# named on the command line, each through bind_settings_load, then bind_settings_save to stdout.
BINDINGS_C = r'''
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "input_bind.h"
int input_pad_family(void) { return 0; }
int input_face_label_button(int i) { return i; }
void rt_logf(const char *fmt, ...) { (void)fmt; }
int main(int argc, char **argv) {
    FILE *f = argc == 2 ? fopen(argv[1], "r") : NULL;
    if (!f) return 2;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strstr(line, " = ");
        if (!eq) continue;
        *eq = 0;
        bind_settings_load(line, eq + 3);
    }
    fclose(f);
    bind_settings_save(stdout);
    return 0;
}
'''
def sdl_flags():
    """SDL3's compiler flags from pkg-config, or [] (Linux only: the Windows runner's pkg-config is a shim
    CreateProcess can't start, and none of this runs there)."""
    pkg = shutil.which('pkg-config') if sys.platform.startswith('linux') else None
    if not pkg:
        return []
    try:
        out = subprocess.run([pkg, '--cflags', '--libs', 'sdl3'], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return []
    return out.stdout.split() if out.returncode == 0 else []


SDL_FLAGS = sdl_flags()


SDK_INCLUDES = ('third_party/rl_achievements/sdk/include', 'third_party/rl_achievements/sdk/third_party/rcheevos/include',
                'third_party/rl_achievements/sdk/third_party/rcheevos/src',
                'third_party/rl_achievements/sdk/third_party/cjson')


class AchievementWiring(unittest.TestCase):
    def test_every_build_path_compiles_the_bridge_and_the_sdk(self):
        for script in ('CMakeLists.txt', 'scripts/build_linux.sh', 'scripts/build_rt_gfx.sh', 'scripts/build_boot.sh'):
            source = text(script)
            self.assertIn('hle/achievements', source, script)
            self.assertIn('host/rl_achievements_sdk', source, script)
            for include in SDK_INCLUDES:
                if script == 'CMakeLists.txt':  # (${RL_ACH_SDK} = ${ROOT}/third_party/rl_achievements/sdk)
                    include = '${RL_ACH_SDK}/' + include.split('/sdk/', 1)[1]
                self.assertIn(include, source, f'{script}: {include}')
        for script in ('scripts/link_gfx.sh', 'scripts/link_boot.sh'):
            self.assertIn('build/rt/hle_achievements.o build/rt/host_rl_achievements_sdk.o', text(script), script)

    def test_the_sdk_unit_is_hidden_and_quiet_in_cmake(self):
        cmake = text('CMakeLists.txt')
        self.assertIn('set_source_files_properties(runtime/host/rl_achievements_sdk.c PROPERTIES', cmake)
        self.assertIn('COMPILE_OPTIONS "-fvisibility=hidden;-w"', cmake)
        self.assertIn('MONADO_VERSION=\\"${MONADO_VERSION}\\"', cmake)

    def test_the_sdk_unit_includes_every_vendored_source(self):
        unit = text('runtime/host/rl_achievements_sdk.c')
        vendored = sorted(p.relative_to(ROOT / 'third_party').as_posix()
                          for p in (ROOT / 'third_party/rl_achievements/sdk').rglob('*.c'))
        included = sorted(re.findall(r'#include "(rl_achievements/[^"]+\.c)"', unit))
        self.assertEqual(included, vendored)
        self.assertIn('#define RC_DISABLE_LUA 1', unit)

    def test_the_licences_travel_with_the_vendored_code(self):
        for rel in ('LICENSE', 'sdk/third_party/rcheevos/LICENSE', 'sdk/third_party/cjson/LICENSE'):
            self.assertTrue((ROOT / 'third_party/rl_achievements' / rel).is_file(), rel)
        self.assertIn('Recomp Achievements', text('NOTICE.md'))
        self.assertNotIn('rl_ach', text('tools/launcher/launcher.cpp'))  # (section 3: no launcher use)

    def test_the_award_hook_is_on_the_native_set_path(self):
        patches = text('games/xcde/patches.py')
        self.assertIn("PATCHES[0x70000b5c8c] = Patch(0xaa1403e0, _award_unlocked, 'RL-ACH'", patches)
        self.assertIn("_prefix('xcde_award_unlocked')", patches)
        self.assertIn('0x70000b5c88: 0x360000f5,  # tbz w21, #0', patches)
        bridge = text('runtime/hle/achievements.c')
        self.assertIn('uint32_t id = (uint32_t)c->x[19] & 0xffffu;', bridge)
        self.assertIn('rl_ach_init("", NULL, NULL)', bridge)  # (events only: no console memory)

    def test_the_session_hooks_are_called(self):
        self.assertIn('xcde_achievements_init();', text('runtime/host/main_boot.c'))
        self.assertIn('xcde_achievements_frame();', text('runtime/hle/framepace.c'))
        adopt = text('runtime/hle/quickstep_save.c')
        adopt = adopt[adopt.index('void quickstep_save_adopt(Cpu *c)'):adopt.index('void quickstep_save_loaded(Cpu *c)')]
        self.assertIn('xcde_achievements_save_loaded();', adopt)
        self.assertIn('xcde_achievements_cheats(xcde_cheats_any_active(&next));', text('runtime/hle/cheats_options.c'))


class ManifestSettings(unittest.TestCase):
    def setUp(self):
        self.manifest = json.loads(text('recomplauncher.json'))

    def test_programs_reach_the_tarball_and_the_appimage(self):
        for part in ('start', 'prepare'):
            programs = self.manifest[part]['program']
            self.assertIn('Monado-x86_64.AppImage', programs)
            self.assertEqual(programs[-1], 'AppRun')  # (a tarball install has no AppImage)

    def written_keys(self):
        keys = set(self.manifest['config'][0]['new'])
        for setting in self.manifest['settings']:
            for choice in setting.get('choices', []):
                keys.update(choice.get('set', {}))
            if 'slider' in setting:
                keys.add(setting['slider']['key'])
            keys.update(a['key'] for a in setting.get('bindings', {}).get('actions', []))
            keys.update(setting.get('defaults', {}))
            keys.update(setting.get('when', {}))
        return keys

    def test_every_written_key_is_read_by_the_runtime(self):
        parser = text('runtime/host/settings_ini.c')
        graphics = text('runtime/graphics_options.h')  # (gfx_keys, read by gfx_load_key)
        graphics = graphics[graphics.index('gfx_keys[GFX_COUNT]'):graphics.index('gfx_labels[GFX_COUNT]')]
        bindings = text('runtime/hle/bindings.c')  # (mouse_*, read by bind_settings_load)
        cheats = re.findall(r'X\((\w+), \d+\)', text('runtime/cheats_options.h'))  # ("cheat_" #name, settings_ini.c)
        self.assertIn('else if (!strcmp(k, "cheat_" #name)) g_settings.cheat_##name', parser)
        for key in sorted(self.written_keys()):
            cheat = re.fullmatch(r'cheat_(\w+?)(?:_percent)?', key)
            if key.startswith('mod_'):
                self.assertIn('!strncmp(k, "mod_", 4)', parser)
            elif cheat and cheat[1] in cheats:
                continue
            elif key.startswith('mouse_'):
                self.assertIn(f'!strcmp(key, "{key}")', bindings, key)
            elif key.startswith('bind_keys_'):
                self.assertIn('if (!strncmp(key, "bind_keys_", 10)) {', bindings)
                self.assertIn(f'"{key[len("bind_keys_"):]}"', bindings[bindings.index('k_ini[BIND_KEY_COUNT]'):], key)
            elif key.startswith('bind_pads_'):
                self.assertIn('if (!strncmp(key, "bind_pads_", 10)) {', bindings)
                self.assertIn(f'"{key[len("bind_pads_"):]}"', bindings[bindings.index('k_ini[BIND_KEY_COUNT]'):], key)
            else:
                self.assertTrue(f'"{key}"' in parser or f'"{key}"' in graphics, key)

    def test_settings_are_grouped_and_hidden_groups_exist(self):
        settings = self.manifest['settings']
        groups = [s.get('group') for s in settings]
        self.assertNotIn(None, groups)
        seen = []
        for g in groups:  # (a group is listed in one run: RecompLauncher prints a heading where the group changes)
            if not seen or seen[-1] != g:
                self.assertNotIn(g, seen, f'group {g} is split')
                seen.append(g)
        self.assertEqual({g['id'] for g in self.manifest['groups']}, {'Cheats', 'Quality of life', 'Troubleshooting'})
        self.assertEqual({g['id'] for g in self.manifest['groups'] if g['advanced']}, {'Cheats', 'Troubleshooting'})  # Quality of life is a normal visible group

    def test_every_setting_has_defaults_for_what_it_shows(self):
        # Before the game first saves xcde.ini, the launcher shows a setting from its defaults.
        for s in self.manifest['settings']:
            if 'slider' in s:
                shown = {s['slider']['key']}
            elif 'bindings' in s:
                shown = {a['key'] for a in s['bindings']['actions']}
            else:
                shown = set().union(*(c['set'] for c in s['choices']))
            shown = {k for k in shown if not k.startswith('mod_')}  # (mod_icons_*: off unless named, settings_mod_enabled)
            self.assertLessEqual(shown, set(s['defaults']), s['id'])
            if 'slider' in s:
                v = float(s['defaults'][s['slider']['key']])
                self.assertTrue(s['slider']['min'] <= v <= s['slider']['max'], s['id'])

    @unittest.skipUnless(sys.platform.startswith('linux') and CLANG, 'requires Linux Clang')
    def test_defaults_and_choices_match_what_the_game_writes(self):
        # The launcher shows the choice whose keys all match xcde.ini, and the game rewrites the whole file when it
        # saves (settings_save). So every value the manifest writes must come back from a load + save unchanged,
        # and its defaults must be what the game writes for a missing key.
        with tempfile.TemporaryDirectory() as d:
            helper = Path(d) / 'resave.c'
            helper.write_text(RESAVE_C, encoding='utf-8')
            exe = Path(d) / 'resave'
            subprocess.run([CLANG, '-O1', '-std=gnu11', '-w', '-D_POSIX_C_SOURCE=200112L',
                            '-Iruntime', '-Iruntime/nvn', '-Iruntime/nvn/maxwell', '-Ithird_party', str(helper),
                            'runtime/host/settings_ini.c', 'runtime/hle/cheats_options.c', 'runtime/hle/graphics.c',
                            'runtime/hle/foliage_distance.c', '-lpthread', '-lm', '-o', str(exe)],
                           cwd=ROOT, check=True)
            ini = Path(d) / 'xcde.ini'

            def resave(values):
                ini.write_text(''.join(f'{k} = {v}\n' for k, v in values.items()), encoding='utf-8')
                subprocess.run([str(exe), str(ini)], check=True)
                out = {}
                for line in ini.read_text(encoding='utf-8').splitlines():
                    if ' = ' in line:
                        k, v = line.split(' = ', 1)
                        out[k] = v
                return out

            bindings = text('runtime/hle/bindings.c')
            look, sens = re.search(r'int g_mouse_look = (\d+), g_mouse_sens = (\d+);', bindings).groups()
            self.assertIn('fprintf(f, "mouse_look = %d\\nmouse_sens = %d\\nmouse_invert = %d\\n"', bindings)
            mouse = {'mouse_look': look, 'mouse_sens': sens, 'mouse_invert': '0'}  # (bindings.c: SDL, not linked here)
            fresh = resave({})
            for s in self.manifest['settings']:
                for k, v in s['defaults'].items():
                    if k.startswith(('bind_keys_', 'bind_pads_')):
                        continue  # (BindingsOnOneLine / ControllerBindings: bindings.c, SDL)
                    self.assertEqual(mouse[k] if k in mouse else fresh.get(k), v, f'{s["id"]}: default {k}')
                written = [c['set'] for c in s.get('choices', [])]
                if 'slider' in s:
                    sl = s['slider']
                    written += [{sl['key']: sl['format'] % sl['min']}, {sl['key']: sl['format'] % sl['max']}]
                for values in written:
                    if set(values) <= set(mouse) or all(k.startswith('bind_pads_') for k in values):
                        continue  # (bind_pads_: ControllerBindings)
                    back = resave(values)
                    for k, v in values.items():
                        self.assertEqual(back.get(k), v, f'{s["id"]}: {k} = {v}')

            # The preset row: each choice is what that preset writes in the game's own menus (quality_policy.h), and
            # it touches every key the presets change, so a preset that moves a new option fails here.
            preset = next(s for s in self.manifest['settings'] if s['id'] == 'gpu_preset')
            self.assertEqual(preset['choices'][0], {'label': 'Custom', 'set': {'gpu_preset': 'custom'}})
            index = {'balanced': 0, 'quality': 1, 'handheld': 2, 'performance': 3, 'potato': 4}

            def applied(p):
                ini.write_text('', encoding='utf-8')
                subprocess.run([str(exe), str(ini), str(p)], check=True)
                return dict(line.split(' = ', 1) for line in ini.read_text(encoding='utf-8').splitlines() if ' = ' in line)
            every = [applied(p) for p in range(5)] + [fresh]
            moved = {k for k in fresh if len({e.get(k) for e in every}) > 1}
            for choice in preset['choices'][1:]:
                values = choice['set']
                self.assertEqual(values, {k: applied(index[values['gpu_preset']])[k] for k in values}, choice['label'])
                self.assertLessEqual(moved, set(values), choice['label'])


    def test_monados_launcher_reads_and_writes_it_the_same_way(self):
        launcher = text('tools/launcher/launcher.cpp')
        self.assertIn('if (keys_from_ini(v, &k1, &k2)) g.key[i] = k1, g.key2[i] = k2, joined[i] = true;', launcher)
        self.assertIn('if (!joined[i]) g.key[i] = key_from_ini(v);', launcher)
        self.assertIn('if (!joined[i]) g.key2[i] = key_from_ini(v);', launcher)
        self.assertIn('fprintf(f, "bind_keys_%s = %s%s%s\\n", k_ini[i], a, *a && *b ? "|" : "", b);', launcher)
        self.assertIn('xcde_key_ini_safe(key_ini_name(g.key[i]))', launcher)
        self.assertIn('const char *alias = sc ? nullptr : xcde_key_alias(v);', launcher)
        # bind_pads_ (GitHub #387): read with the game's names and precedence, written after bind_pad_
        self.assertIn('int h = xcde_pad_from_name(v, k_pad_ini);', launcher)
        self.assertIn('if (h >= 0 && !pad_joined[i]) g.pad[i] = h;', launcher)
        self.assertIn('fprintf(f, "bind_pads_%s = %s\\n", k_ini[i], xcde_pad_name(g.pad[i], k_pad_ini));', launcher)
        game = text('runtime/hle/bindings.c')
        ini = lambda src, start: re.findall(r'"(\w+)"', src[src.index(start):src.index('};', src.index(start))])
        self.assertEqual(ini(launcher, 'k_pad_ini[PADB_COUNT] = {'), ini(game, 'k_pad_ini[PADB_HOST_COUNT] = {'))

    def test_hdr_and_button_prompt_settings(self):
        ids = [s['id'] for s in self.manifest['settings']]
        self.assertIn('hdr', ids)
        prompts = next(s for s in self.manifest['settings'] if s['id'] == 'button_icons')
        self.assertEqual([c['set']['button_icons'] for c in prompts['choices']],
                         ['auto', 'switch', 'xbox', 'playstation', 'keyboard'])
        self.assertIn('RECOMPLAUNCHER_PAD', text('runtime/host/settings_ini.c'))

    def test_release_carries_the_linux_tarball(self):
        workflow = text('.github/workflows/release.yml')
        self.assertIn('tarball="Monado-${VERSION}-Linux-x86_64.tar.zst"', workflow)
        self.assertIn('--tarball "dist/$tarball"', workflow)
        self.assertIn("ap.add_argument('--tarball'", text('tools/package/make_appimage.py'))


@unittest.skipUnless(sys.platform.startswith('linux') and CLANG and SDL_FLAGS, 'requires Linux Clang and SDL3')
class BindingsOnOneLine(unittest.TestCase):
    """bind_keys_<input> (runtime/hle/bindings.c, key_names.h): RecompLauncher's key-bindings list, beside the
    two-line form older Monado builds read."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / 'b.c').write_text(BINDINGS_C, encoding='utf-8')
        cls.exe = d / 'b'
        subprocess.run([CLANG, '-O1', '-std=gnu11', '-w', '-Iruntime', '-Iruntime/nvn', '-Ithird_party', str(d / 'b.c'),
                        'runtime/hle/bindings.c', *SDL_FLAGS, '-o', str(cls.exe)], cwd=ROOT, check=True)
        cls.ini = d / 'x.ini'
        cls.keys = next(s for s in json.loads(text('recomplauncher.json'))['settings'] if s['id'] == 'keys')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def load(self, *lines):
        self.ini.write_text(''.join(f'{line}\n' for line in lines), encoding='utf-8')
        out = subprocess.run([str(self.exe), str(self.ini)], capture_output=True, text=True, check=True).stdout
        values = {}
        for line in out.splitlines():
            key, _, value = line.partition(' =')
            values[key] = value[1:]
        return values

    def test_the_manifest_lists_every_input_with_the_games_defaults(self):
        fresh = {k: v for k, v in self.load().items() if k.startswith('bind_keys_')}
        self.assertEqual(self.keys['defaults'], fresh)
        self.assertEqual([a['key'] for a in self.keys['bindings']['actions']], list(fresh))
        self.assertEqual((self.keys['bindings']['separator'], self.keys['bindings']['max']), ('|', 2))

    def test_an_older_file_keeps_its_keys_and_gains_the_one_line_form(self):
        out = self.load('bind_layout = 2', 'bind_key_a = G', 'bind_key2_a = H', 'bind_key_x = K', 'bind_key2_x = none')
        self.assertEqual((out['bind_key_a'], out['bind_key2_a'], out['bind_keys_a']), ('G', 'H', 'G|H'))
        self.assertEqual((out['bind_key_x'], out['bind_key2_x'], out['bind_keys_x']), ('K', 'none', 'K'))
        self.assertEqual(out['bind_keys_b'], 'Space|Backspace')

    def test_the_one_line_form_wins_wherever_it_is(self):
        for lines in (('bind_key_a = G', 'bind_key2_a = H', 'bind_keys_a = K|L'),
                      ('bind_keys_a = K|L', 'bind_key_a = G', 'bind_key2_a = H')):
            out = self.load(*lines)
            self.assertEqual((out['bind_key_a'], out['bind_key2_a'], out['bind_keys_a']), ('K', 'L', 'K|L'), lines)
        out = self.load('bind_keys_x = ', 'bind_key_x = I')  # (no keys: the action is unbound)
        self.assertEqual((out['bind_key_x'], out['bind_key2_x'], out['bind_keys_x']), ('none', 'none', ''))

    def test_a_line_it_cannot_read_leaves_the_two_line_form(self):
        for bad in ('Nonsense|G', 'G|H|J'):
            out = self.load('bind_key_a = G', 'bind_key2_a = H', f'bind_keys_a = {bad}')
            self.assertEqual(out['bind_keys_a'], 'G|H', bad)

    def test_every_name_recomplauncher_writes_is_read(self):
        # ui/app.js keyName(): letters, digits, F1-F12, its own names, "Numpad N", else KeyboardEvent.code
        names = [chr(c) for c in range(ord('A'), ord('Z') + 1)] + [str(n) for n in range(10)] + \
            [f'F{n}' for n in range(1, 13)] + [f'Numpad {n}' for n in range(10)] + \
            ['Space', 'Return', 'Tab', 'Backspace', 'Shift', 'Ctrl', 'Alt', 'Up', 'Down', 'Left', 'Right', 'Page Up',
             'Page Down', 'Caps Lock', 'Mouse Left', 'Mouse Middle', 'Mouse Right', 'Mouse 4', 'Mouse 5', 'Wheel Up',
             'Wheel Down', 'Minus', 'Equal', 'BracketLeft', 'BracketRight', 'Backslash', 'Semicolon', 'Quote',
             'Backquote', 'Comma', 'Period', 'Slash', 'Delete', 'Insert', 'Home', 'End', 'NumpadAdd',
             'NumpadSubtract', 'NumpadMultiply', 'NumpadDivide', 'NumpadDecimal', 'Pause', 'ScrollLock',
             'PrintScreen', 'NumLock', 'ContextMenu']
        rl_value = re.compile(r'^(\s*bind_keys_y\s*=\s*)([^;#]*?)(\s*(?:[;#].*)?)$')  # (profile.rs key_line, INI)
        for name in names:
            out = self.load('bind_key_y = F13', f'bind_keys_y = {name}')
            self.assertNotEqual(out['bind_key_y'], 'F13', name)  # (read: else the whole line is skipped)
            written = out['bind_keys_y']
            self.assertEqual(rl_value.match(f'bind_keys_y = {written}')[2], written, name)  # (the launcher reads it back)
            self.assertNotRegex(written, r'["\']', name)  # (the launcher unquotes a quoted value)
            self.assertEqual(self.load(f'bind_keys_y = {written}')['bind_keys_y'], written, name)


@unittest.skipUnless(sys.platform.startswith('linux') and CLANG and SDL_FLAGS, 'requires Linux Clang and SDL3')
class ControllerBindings(unittest.TestCase):
    """bind_pads_<input> (GitHub #387; runtime/hle/bindings.c, key_names.h): RecompLauncher's controller list and the
    face-button row, beside bind_pad_ (which older builds read)."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / 'b.c').write_text(BINDINGS_C, encoding='utf-8')
        cls.exe = d / 'b'
        subprocess.run([CLANG, '-O1', '-std=gnu11', '-w', '-Iruntime', '-Iruntime/nvn', '-Ithird_party', str(d / 'b.c'),
                        'runtime/hle/bindings.c', *SDL_FLAGS, '-o', str(cls.exe)], cwd=ROOT, check=True)
        cls.ini = d / 'x.ini'
        settings = json.loads(text('recomplauncher.json'))['settings']
        cls.pad = next(s for s in settings if s['id'] == 'pad')
        cls.face = next(s for s in settings if s['id'] == 'face_buttons')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    load = BindingsOnOneLine.load

    def test_the_manifest_lists_every_button_with_the_games_defaults(self):
        fresh = {k: v for k, v in self.load().items() if k.startswith('bind_pads_')}
        self.assertEqual(self.pad['defaults'], fresh)
        self.assertEqual([a['key'] for a in self.pad['bindings']['actions']], list(fresh))
        self.assertTrue(all(a.get('pad') for a in self.pad['bindings']['actions']))
        self.assertEqual(self.pad['bindings']['max'], 1)
        self.assertEqual(self.face['defaults'], {k: fresh[k] for k in self.face['defaults']})

    def test_the_face_button_choices_come_back_as_written(self):
        for choice in self.face['choices']:
            out = self.load(*(f'{k} = {v}' for k, v in choice['set'].items()))
            self.assertEqual({k: out[k] for k in choice['set']}, choice['set'], choice['label'])
        out = self.load('bind_pads_a = A', 'bind_pads_b = B', 'bind_pads_x = X', 'bind_pads_y = Y')
        self.assertEqual([out[f'bind_pad_{k}'] for k in 'abxy'], ['label_a', 'label_b', 'label_x', 'label_y'])

    def test_the_one_line_form_wins_wherever_it_is(self):
        for lines in (('bind_pad_a = north', 'bind_pads_a = LB'), ('bind_pads_a = LB', 'bind_pad_a = north')):
            out = self.load(*lines)
            self.assertEqual((out['bind_pad_a'], out['bind_pads_a']), ('lshoulder', 'LB'), lines)

    def test_an_older_file_keeps_its_buttons_and_gains_the_new_line(self):
        out = self.load('bind_layout = 2', 'bind_pad_a = south', 'bind_pad_b = east', 'bind_pad_zl = rpaddle1')
        self.assertEqual((out['bind_pads_a'], out['bind_pads_b'], out['bind_pads_zl']), ('south', 'east', 'rpaddle1'))

    def test_a_line_it_cannot_read_leaves_bind_pad(self):
        for bad in ('', 'F', 'Space', 'Nonsense', 'A|B'):
            out = self.load('bind_pad_a = west', f'bind_pads_a = {bad}')
            self.assertEqual(out['bind_pads_a'], 'west', repr(bad))

    def test_every_name_recomplauncher_writes_is_read(self):
        # ui/app.js PAD_NAMES: the Xbox name, or the PlayStation one for a PlayStation pad
        names = {'A': 'A', 'Cross': 'A', 'B': 'B', 'Circle': 'B', 'X': 'X', 'Square': 'X', 'Y': 'Y', 'Triangle': 'Y',
                 'LB': 'LB', 'L1': 'LB', 'RB': 'RB', 'R1': 'RB', 'LT': 'LT', 'L2': 'LT', 'RT': 'RT', 'R2': 'RT',
                 'LS': 'LS', 'L3': 'LS', 'RS': 'RS', 'R3': 'RS', 'Back': 'Back', 'Share': 'Back', 'Start': 'Start',
                 'Options': 'Start', 'D-Pad Up': 'D-Pad Up', 'D-Pad Down': 'D-Pad Down', 'D-Pad Left': 'D-Pad Left',
                 'D-Pad Right': 'D-Pad Right'}
        for name, written in names.items():
            out = self.load('bind_pad_minus = rpaddle2', f'bind_pads_minus = {name}')
            self.assertEqual(out['bind_pads_minus'], written, name)
            self.assertEqual(self.load(f'bind_pads_minus = {written}')['bind_pads_minus'], written, name)


class SetupStepWrongInput(unittest.TestCase):
    def run_main(self, env, *argv):
        printed = io.StringIO()
        with mock.patch.dict(os.environ, env, clear=False), contextlib.redirect_stdout(printed):
            code = gb.main(list(argv))
        return code, printed.getvalue().splitlines()

    def test_an_unusable_package_sends_the_player_back_to_their_copy(self):
        with tempfile.TemporaryDirectory() as d:
            package = Path(d) / 'game.nup'
            package.write_bytes(b'NUP' + b'\0' * 61)
            with mock.patch.object(gb, 'nup_package', side_effect=gb.nup.NupError('Not the 2.0.0 update.')):
                code, lines = self.run_main({'RECOMPLAUNCHER': '1'}, '--root', str(package))
        self.assertEqual(code, 2)
        self.assertEqual(lines[-1], 'wrong-input game Not the 2.0.0 update.')

    def test_own_launcher_runs_print_no_wrong_input_line(self):
        with mock.patch.object(gb, 'nup_package', side_effect=gb.nup.NupError('Not the 2.0.0 update.')):
            code, lines = self.run_main({'RECOMPLAUNCHER': ''}, '--root', '/nonexistent.nup')
        self.assertEqual(code, 2)
        self.assertFalse(any(line.startswith('wrong-input') for line in lines))

    def test_a_failed_dump_check_is_a_wrong_input_too(self):
        result = types.SimpleNamespace(ok=False, warnings=[],
                                       messages=['Unsupported version: 2.0.0 is expected.', '  main: build-id found x'])
        fake_check = types.SimpleNamespace(check_dump=lambda *a, **k: result)
        printed = io.StringIO()
        with mock.patch.dict(sys.modules, {'check_dump': fake_check}), \
                mock.patch.object(gb, 'load_profile', return_value={}), \
                mock.patch.dict(os.environ, {'RECOMPLAUNCHER': '1'}), contextlib.redirect_stdout(printed), \
                self.assertRaises(SystemExit) as stop:
            gb.validate(Path('/dump'), Path('/resources'))
        self.assertEqual(stop.exception.code, 2)
        self.assertEqual(printed.getvalue().splitlines()[-1],
                         'wrong-input game Unsupported version: 2.0.0 is expected.')


class AchievementListDraft(unittest.TestCase):
    def test_events_list_from_award_rows(self):
        awards = {1: {'comment1': 1, 'comment2': 2, 'difficulty': 1},
                  12: {'comment1': 23, 'comment2': 24, 'difficulty': 3}}
        texts = {1: {'name': 'Do a lot of damage.'}, 2: {'name': 'Dealt 3000 damage.'},
                 23: {'name': '???'}, 24: {'name': 'Won without doing anything.'}}
        draft = make_list.build_list(awards, texts, '>=22.0.0')
        self.assertEqual((draft['format'], draft['game'], draft['source'], draft['versions']),
                         (1, 'monado-fix-portable', 'events', '>=22.0.0'))
        first, hidden = draft['achievements']
        self.assertEqual(first, {'id': 1, 'title': 'Do a lot of damage.', 'description': 'Dealt 3000 damage.',
                                 'points': 5, 'event': 'award_1'})
        self.assertEqual((hidden['title'], hidden['points'], hidden['event']),
                         ('Won without doing anything.', 25, 'award_12'))

    def test_the_game_id_matches_the_runtime(self):
        self.assertIn(f'#define XCDE_RL_GAME_ID "{make_list.GAME_ID}"', text('runtime/hle/achievements.c'))


if __name__ == '__main__':
    unittest.main()
