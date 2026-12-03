"""Draft the Recomp Achievements list for Monado from your own copy of the game.

    python tools/achievements/make_list.py <dump folder or .nup> [--lang gb] [--versions ">=22.0.0"] [-o list.json]

The game's own achievements (MNU_playaward in romfs/bdat/bdat_menu_award.bdat, rows 1..200) are what the runtime reports
to RecompLauncher, each as the code event award_<row id> (runtime/hle/achievements.c). This writes an `events` list in
the Recomp Achievements format (third_party/rl_achievements; the SPEC.md of github.com/elripalda/RecompAchievements)
with one achievement per award: the
title and description come from the game's own text in your copy, points from the award's difficulty (1 -> 5, 2 -> 10,
3 -> 25). `type` (progression / win / missable) is left for the list makers. The output holds text from the game: keep
it to yourself or paste it into RecompLauncher's List Builder; never commit it (Constitution art. I).
"""
import argparse
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools' / 'tours'))
sys.path.insert(0, str(ROOT / 'tools' / 'extract'))
import bdat1  # noqa: E402  (the Xenoblade 1 BDAT reader)

GAME_ID = 'monado-fix-portable'  # runtime/hle/achievements.c XCDE_RL_GAME_ID
POINTS = {1: 5, 2: 10, 3: 25}
LANGS = ('gb', 'fr', 'ge', 'it', 'sp', 'jp', 'kr', 'cn', 'tw')


def read_romfs(dump, rel):
    """A romfs file from a dump folder (exefs/ + romfs/) or a .nup package (tools/extract/nup.py)."""
    dump = Path(dump)
    if dump.is_file():
        import nup
        if not nup.is_package(dump):
            raise SystemExit(f'{dump}: not a .nup package or a dump folder')
        return nup.NupPackage(dump).read('romfs/' + rel)
    path = dump / 'romfs' / rel
    if not path.is_file():
        raise SystemExit(f'{path} not found: pass the folder that holds exefs/ and romfs/')
    return path.read_bytes()


def tables(data):
    count = struct.unpack_from('<I', data, 0)[0]
    for offset in struct.unpack_from('<%dI' % count, data, 8):
        name, _cols, rows = bdat1.table(data, offset)
        yield name, dict(rows)


def one_table(data, wanted):
    for name, rows in tables(data):
        if name == wanted:
            return rows
    raise SystemExit(f'table {wanted} not found')


def build_list(awards, texts, versions=None):
    achievements = []
    for award_id in sorted(awards):
        row = awards[award_id]
        goal = texts.get(row['comment1'], {}).get('name', '').strip()
        done = texts.get(row['comment2'], {}).get('name', '').strip()
        title = done if not goal or goal == '???' else goal
        achievements.append({
            'id': award_id,
            'title': title or f'Achievement {award_id}',
            'description': done or goal,
            'points': POINTS.get(row['difficulty'], 5),
            'event': f'award_{award_id}',
        })
    result = {'format': 1, 'game': GAME_ID, 'source': 'events'}
    if versions:
        result['versions'] = versions
    result['achievements'] = achievements
    return result


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('dump', help='the folder with exefs/ and romfs/, or a .nup package')
    ap.add_argument('--lang', default='gb', choices=LANGS, help='the text language (gb = English)')
    ap.add_argument('--versions', help='Monado versions the list was checked on, like ">=22.0.0"')
    ap.add_argument('-o', '--output', type=Path, help='write here instead of printing')
    a = ap.parse_args(argv)
    awards = one_table(read_romfs(a.dump, 'bdat/bdat_menu_award.bdat'), 'MNU_playaward')
    texts = one_table(read_romfs(a.dump, f'bdat/{a.lang}/bdat_menu_award_ms.bdat'), 'MNU_playaward_ms')
    text = json.dumps(build_list(awards, texts, a.versions), ensure_ascii=False, indent=2) + '\n'
    if a.output:
        a.output.write_text(text, encoding='utf-8')
        print(f'{a.output}: {len(awards)} achievements')
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main())
