"""tools/mods/bdat_make_patch.py: edited .bdat -> BDAT delta patch (runtime/services/bdat_patch.h). No game data:
a small table in the game's layout is built here (unscrambled: flags 0, which tools/tours/bdat1.py also reads)."""
import io
import json
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'mods'))
import bdat_make_patch  # noqa: E402

# (name, kind, vt, offset, count): u8 lv, two s16 "dup" (the second is "dup#2"), f32 rate, u16[3] arr, text name
COLS = [('lv', 1, 1, 0, 1), ('dup', 1, 5, 2, 1), ('dup', 1, 5, 4, 1), ('rate', 1, 8, 8, 1), ('arr', 2, 2, 12, 3),
        ('name', 1, 7, 20, 1)]
ROW = 24


def build(rows, names=('alpha', 'beta')):
    """rows: [(lv, dup1, dup2, rate, (a, b, c))]; one table "T", row IDs from 1."""
    t = bytearray(0x24)
    names_off = len(t)
    t += b'T\0'
    mem_off = len(t)
    t += bytes(6 * len(COLS))
    for i, (name, kind, vt, off, cnt) in enumerate(COLS):
        info = len(t)
        t += struct.pack('<BBH', kind, vt, off) + (struct.pack('<H', cnt) if kind == 2 else b'')
        nameo = len(t)
        t += name.encode() + b'\0'
        struct.pack_into('<HHH', t, mem_off + 6 * i, info, 0, nameo)
    if len(t) % 2:
        t += b'\0'
    hash_off = len(t)
    t += bytes(8)
    rows_off = len(t)
    t += bytes(ROW * len(rows))
    str_off = len(t)
    text_at = []
    for s in names:
        text_at.append(len(t))
        t += s.encode() + b'\0'
    for r, (lv, d1, d2, rate, arr) in enumerate(rows):
        struct.pack_into('<BxhhxxfHHHxxI', t, rows_off + r * ROW, lv, d1, d2, rate, *arr, text_at[r])
    t[0:4] = b'BDAT'
    struct.pack_into('<HHHHHHHHHHIIHH', t, 4, 0, names_off, ROW, hash_off, 4, rows_off, len(rows), 1, 0, 0,
                     str_off, len(t) - str_off, mem_off, len(COLS))
    head = struct.pack('<III', 1, 12 + len(t), 12)
    return head + bytes(t)


class BdatMakePatchTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.orig = os.path.join(self.tmp.name, 'orig.bdat')
        with open(self.orig, 'wb') as f:
            f.write(build([(10, 1, 2, 1.5, (1, 2, 3)), (11, 3, 4, 2.0, (4, 5, 6))]))

    def edited(self, rows, names=('alpha', 'beta')):
        path = os.path.join(self.tmp.name, 'edit.bdat')
        with open(path, 'wb') as f:
            f.write(build(rows, names))
        return path

    def test_numeric_changes_become_a_patch(self):
        problems = []
        patch = bdat_make_patch.diff(self.orig, self.edited([(10, 1, -7, 0.3, (1, 9, 3)), (99, 3, 4, 2.0, (4, 5, 6))]),
                                     problems)
        self.assertEqual(problems, [])
        # the second "dup" is dup#2; unchanged array elements are null; 0.3 as the float32 it reads back as
        self.assertEqual(patch, {'T': {'1': {'dup#2': -7, 'rate': 0.3, 'arr': [None, 9, None]}, '2': {'lv': 99}}})

    def test_no_change_is_an_empty_patch(self):
        self.assertEqual(bdat_make_patch.diff(self.orig, self.orig, []), {})

    def test_text_changes_become_a_patch(self):
        problems = []
        patch = bdat_make_patch.diff(self.orig, self.edited([(10, 1, 2, 1.5, (1, 2, 3)), (11, 3, 4, 2.0, (4, 5, 6))],
                                                            ('alpha', 'gamma \u00e9')), problems)
        self.assertEqual(problems, [])
        self.assertEqual(patch, {'T': {'2': {'name': 'gamma \u00e9'}}})

    def test_added_rows_become_new_rows(self):
        problems = []
        rows = [(10, 1, 2, 1.5, (1, 2, 3)), (11, 3, 4, 2.0, (4, 5, 6)), (0, 0, 9, 0.0, (0, 7, 0)), (0, 0, 0, 0.0, (0, 0, 0))]
        patch = bdat_make_patch.diff(self.orig, self.edited(rows, ('alpha', 'beta', 'new', '')), problems)
        self.assertEqual(problems, [])
        # (only what differs from a zero row with empty text; an all-zero row is still written, as {})
        self.assertEqual(patch, {'T': {'3': {'dup#2': 9, 'arr': [None, 7, None], 'name': 'new'}, '4': {}}})

    def test_removed_or_gapped_rows_are_reported(self):
        problems = []
        bdat_make_patch.diff(self.orig, self.edited([(10, 1, 2, 1.5, (1, 2, 3))], ('alpha',)), problems)
        self.assertEqual(len(problems), 1)
        self.assertIn('removed rows', problems[0])

    def test_converts_a_whole_mod(self):
        game = os.path.join(self.tmp.name, 'romfs')
        mod = os.path.join(self.tmp.name, 'mods', 'balance')
        os.makedirs(os.path.join(game, 'bdat', 'gb'))
        os.makedirs(os.path.join(mod, 'romfs', 'bdat', 'gb'))
        for rel in ('bdat_common.bdat', os.path.join('gb', 'x_ms.bdat')):
            with open(os.path.join(game, 'bdat', rel), 'wb') as f:
                f.write(build([(10, 1, 2, 1.5, (1, 2, 3)), (11, 3, 4, 2.0, (4, 5, 6))]))
        with open(os.path.join(mod, 'romfs', 'bdat', 'bdat_common.bdat'), 'wb') as f:
            f.write(build([(12, 1, 2, 1.5, (1, 2, 3)), (11, 3, 4, 2.0, (4, 5, 6))]))
        with open(os.path.join(mod, 'romfs', 'bdat', 'gb', 'x_ms.bdat'), 'wb') as f:
            f.write(build([(10, 1, 2, 1.5, (1, 2, 3)), (11, 3, 5, 2.0, (4, 5, 6))]))
        with open(os.path.join(mod, 'romfs', 'bdat', 'not_in_game.bdat'), 'wb') as f:
            f.write(build([(1, 1, 1, 1.0, (1, 1, 1)), (1, 1, 1, 1.0, (1, 1, 1))]))
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            status = bdat_make_patch.main(['--game', game, '--mod', mod])
        self.assertEqual(status, 2)  # (not_in_game.bdat stays a whole-file mod)
        self.assertIn('not_in_game.bdat: not a game file', err.getvalue())
        with open(os.path.join(mod, 'bdat', 'bdat_common.json')) as f:
            self.assertEqual(json.load(f), {'T': {'1': {'lv': 12}}})
        with open(os.path.join(mod, 'bdat', 'gb', 'x_ms.json')) as f:
            self.assertEqual(json.load(f), {'T': {'2': {'dup#2': 5}}})


if __name__ == '__main__':
    unittest.main()
