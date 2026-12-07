#!/usr/bin/env python3
"""Make BDAT delta patches (runtime/services/bdat_patch.h) from edited .bdat files.

A whole-file .bdat mod replaces the table file, so two such mods overwrite each other. A patch lists only the values
that changed; patches from several mods are merged into the game's file at boot and stack.

  python tools/mods/bdat_make_patch.py <original.bdat> <edited.bdat> [-o patch.json]
      one file: the numeric cells that differ, as JSON (stdout without -o)
  python tools/mods/bdat_make_patch.py --game targets/romfs --mod mods/<name>
      a whole mod: every romfs/bdat/**.bdat of the mod is compared with the game's copy and written as
      mods/<name>/bdat/<same path>.json (move or delete romfs/bdat/<file>.bdat afterwards, or it still replaces the
      whole file - the patch then applies on top of it, harmless but pointless)

Changed numbers and text, and rows added after a table's last row, become patch values. Removed rows, added or
removed tables and changed table layouts cannot be expressed as a patch: they are listed on stderr and the exit
status is 2, so keep such a file as a whole-file mod.
"""
import argparse
import json
import math
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tours'))
import bdat1  # noqa: E402  (the table reader shared with the tour generators)


def tables(path):
    """{table: (columns, {row ID: {column key: value}})}. Column keys as the patcher takes them: the name, and
    "name#2" for a second column of the same name (bdat_common JNL_PCrelatelist has two on_pain6)."""
    with open(path, 'rb') as f:
        data = f.read()
    n = struct.unpack_from('<I', data, 0)[0]
    out = {}
    for off in struct.unpack_from('<%dI' % n, data, 8):
        name, cols, rows = bdat1.table(data, off)  # (names descrambled; its rows are keyed by name, so read ours)
        _flags, _names, row_size, _hash, _hash_n, rows_off = struct.unpack_from('<HHHHHH', data, off + 4)
        seen, keyed = {}, []
        for c in cols:
            seen[c[0]] = seen.get(c[0], 0) + 1
            keyed.append((c[0] if seen[c[0]] == 1 else '%s#%d' % (c[0], seen[c[0]]),) + tuple(c))
        table_rows = {}
        for i, (rid, by_name) in enumerate(rows):
            vals = {}
            for key, cname, kind, vt, coff, cnt in keyed:
                if vt == 7 or vt not in bdat1.VT:
                    vals[key] = by_name.get(cname)  # (text: compared as text, never patched)
                    continue
                fmt, size = bdat1.VT[vt]
                at = off + rows_off + i * row_size + coff
                v = [struct.unpack_from(fmt, data, at + k * size)[0] for k in range(cnt)]
                vals[key] = v if kind == 2 else v[0]
            table_rows[rid] = vals
        out[name] = (keyed, table_rows)
    return out


def f32(v):
    """The shortest decimal that reads back as the same 32-bit float (2.5, not 2.5000000000000004)."""
    if math.isnan(v) or math.isinf(v):
        return None
    want = struct.pack('<f', v)
    for digits in range(6, 18):
        s = '%.*g' % (digits, v)
        if struct.pack('<f', float(s)) == want:
            return float(s)
    return v


def diff(orig_path, edit_path, problems):
    orig, edit = tables(orig_path), tables(edit_path)
    patch = {}
    for name in sorted(set(orig) | set(edit)):
        if name not in edit or name not in orig:
            problems.append('%s: table %s %s' % (edit_path, name, 'removed' if name not in edit else 'added'))
            continue
        (ocols, orows), (ecols, erows) = orig[name], edit[name]
        if [c[1:] for c in ocols] != [c[1:] for c in ecols]:
            problems.append('%s: table %s changed its columns' % (edit_path, name))
            continue
        if not set(orows) <= set(erows):
            problems.append('%s: table %s has removed rows (a patch can only add rows)' % (edit_path, name))
            continue
        last = max(orows) if orows else 0
        added = sorted(set(erows) - set(orows))
        if orows and added != list(range(last + 1, last + 1 + len(added))):
            problems.append('%s: table %s has added rows that are not right after its last row' % (edit_path, name))
            continue
        for rid in sorted(erows):
            # a new row starts as zeros with empty text (the patcher's default), so only what differs is written
            base = orows.get(rid) or {c[0]: ('' if c[3] == 7 else [0] * c[5] if c[2] == 2 else 0) for c in ocols}
            cells = {}
            for cname, _name, kind, vt, _off, _cnt in ocols:
                a, b = base.get(cname), erows[rid].get(cname)
                if a == b:
                    continue
                if vt == 7:
                    if kind == 2:
                        problems.append('%s: %s #%d %s: a text array changed (cannot be patched)' % (edit_path, name, rid, cname))
                    else:
                        cells[cname] = b if b is not None else ''
                    continue
                if vt == 8:
                    if kind == 2:  # (no float arrays in the game's tables; kept general)
                        b = [f32(x) for x in b]
                    else:
                        b = f32(b)
                if kind == 2:
                    b = [y if x != y else None for x, y in zip(list(a), list(b))]  # null: element unchanged
                cells[cname] = b
            if cells or rid not in orows:  # (an added row is written even when it is all zeros)
                patch.setdefault(name, {})[str(rid)] = cells
    return patch


def write(patch, path):
    text = json.dumps(patch, indent=1, ensure_ascii=False) + '\n'
    if path == '-':
        sys.stdout.write(text)
    else:
        os.makedirs(os.path.dirname(path) or '.', exist_ok=True)
        with open(path, 'w', encoding='utf-8') as f:
            f.write(text)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('original', nargs='?')
    ap.add_argument('edited', nargs='?')
    ap.add_argument('-o', '--output', default='-')
    ap.add_argument('--game', help='the game romfs folder (targets/romfs)')
    ap.add_argument('--mod', help='a mod folder (mods/<name>) with romfs/bdat/*.bdat to convert')
    a = ap.parse_args(argv)
    problems = []
    if a.mod:
        if not a.game:
            ap.error('--mod needs --game')
        src = os.path.join(a.mod, 'romfs', 'bdat')
        done = 0
        for root, _dirs, files in os.walk(src):
            for fn in sorted(files):
                if not fn.lower().endswith('.bdat'):
                    continue
                rel = os.path.relpath(os.path.join(root, fn), src)
                orig = os.path.join(a.game, 'bdat', rel)
                if not os.path.isfile(orig):
                    problems.append('%s: not a game file (keep it as a whole-file mod)' % rel)
                    continue
                patch = diff(orig, os.path.join(root, fn), problems)
                out = os.path.join(a.mod, 'bdat', rel[:-5] + '.json')
                write(patch, out)
                print('%s: %d values -> %s' % (rel, sum(len(c) for t in patch.values() for c in t.values()), out))
                done += 1
        if not done:
            print('no .bdat files in %s' % src)
    else:
        if not (a.original and a.edited):
            ap.error('give <original.bdat> <edited.bdat>, or --game and --mod')
        write(diff(a.original, a.edited, problems), a.output)
    for p in problems:
        print('warning: ' + p, file=sys.stderr)
    return 2 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
