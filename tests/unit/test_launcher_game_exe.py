"""The launcher finds and names the platform's game executable (Linux: monado, never build/xcde.exe)."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LAUNCHER = (ROOT / 'tools/launcher/launcher.cpp').read_text(encoding='utf-8')


class LauncherGameExe(unittest.TestCase):
    def test_messages_do_not_hardcode_the_windows_executable(self):
        # Code lines only: comments may still describe the Windows layout.
        code = '\n'.join(line.split('//', 1)[0] for line in LAUNCHER.splitlines())
        self.assertNotIn('xcde.exe', code.replace('"build/xcde.exe"', '').replace('"xcde.exe"', ''))
        self.assertIn('T("Falta %s (compila el juego primero)."), GAME_EXE)', LAUNCHER)

    def test_the_game_beside_the_launcher_wins(self):
        # CMake writes the game and the launcher to the same folder (also with -DMONADO_OUT_DIR), the AppImage has
        # both in usr/bin: look there before <root>/GAME_EXE.
        body = re.search(r'static std::string game_exe\(\) \{(.*?)\n\}', LAUNCHER, re.S).group(1)
        self.assertLess(body.index('g_exe_dir'), body.index('path(GAME_EXE)'))
        self.assertIn('g_exe_dir = g_root;', LAUNCHER)
        # every start / probe of the game goes through it
        self.assertEqual(LAUNCHER.count('path(GAME_EXE)'), 1)  # (only game_exe()'s fallback)
        self.assertNotIn('exists(GAME_EXE)', LAUNCHER)


if __name__ == '__main__':
    unittest.main()
