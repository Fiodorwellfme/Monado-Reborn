#!/usr/bin/env python3
"""Split translations/ui/strings.tsv into per-locale runtime files (see translations/ui/README.md).

Usage: gen_ui_strings.py <strings.tsv> --split-dir DIR
Columns: msgid (the English source string), ctx (optional context, usually empty), then one column per locale
in runtime/ui_locale.h enum order (es, ja, ...). Writes one <code>.tsv per locale (msgid/ctx/translation rows)
into DIR; the binaries load those at runtime (runtime/ui/i18n.h), so a translation update is a file copy, not
an embedded rebuild. Empty locale cells fall back to the English msgid at lookup time.
Fails (exit 1) on duplicate keys or a placeholder mismatch against the msgid: both would garble the UI.
"""
import re
import sys
from pathlib import Path

# No space flag: "% low" / "75 % of" are literal percents in labels, never formats; real specs attach directly.
SPEC = re.compile(r"%(?:\d+\$)?[#0\-+']*(?:\d+|\*(?:\d+\$)?)?(?:\.(?:\d+|\*(?:\d+\$)?))?(?:hh|ll|[hljztL])?[diouxXeEfFgGaAcsSpn%]")


def placeholders(text):
    return [m.group(0) for m in SPEC.finditer(text) if not m.group(0).endswith("%") or m.group(0) == "%"]


def unescape(cell):
    out, i = [], 0
    while i < len(cell):
        c = cell[i]
        if c == "\\" and i + 1 < len(cell):
            nxt = cell[i + 1]
            out.append({"n": "\n", "t": "\t", "r": "\r", "\\": "\\", "0": "\0"}.get(nxt, "\\" + nxt))
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def tsv_escape(text):
    return "".join({"\\": "\\\\", "\n": "\\n", "\t": "\\t", "\r": "\\r", "\0": "\\0"}.get(ch, ch) for ch in text)


def parse_catalog(src):
    """(locales, entries) from a strings.tsv: entries are (msgid, ctx, [msgid, locale cells...]) sorted by key."""
    lines = [ln.rstrip("\r\n") for ln in src.read_text(encoding="utf-8").split("\n")]
    rows = [ln for ln in lines if ln.strip() and not ln.startswith("# ")]  # ("# " = comment; "##..." can be a msgid)
    if not rows:
        sys.exit(f"{src}: empty catalog")
    header = rows[0].split("\t")
    if len(header) < 3 or header[0] != "msgid" or header[1] != "ctx":
        sys.exit(f"{src}: header must be 'msgid<TAB>ctx<TAB><locale>...' (got {rows[0]!r})")
    locales = header[2:]
    entries = []  # (msgid, ctx, [en_cell, locale cells...])
    seen = set()
    for ln in rows[1:]:
        cells = ln.split("\t")
        if len(cells) != len(header):
            sys.exit(f"{src}: row has {len(cells)} cells, header has {len(header)}: {ln[:80]!r}")
        msgid, ctx = unescape(cells[0]), unescape(cells[1])
        if not msgid:
            sys.exit(f"{src}: empty msgid in row {ln[:80]!r}")
        if (msgid, ctx) in seen:
            sys.exit(f"{src}: duplicate key ({msgid!r}, {ctx!r})")
        seen.add((msgid, ctx))
        cells = [unescape(c) for c in cells[2:]]
        want = placeholders(msgid)
        for loc, cell in zip(locales, cells):
            if cell and placeholders(cell) != want:
                sys.exit(f"{src}: placeholder mismatch in {loc} for msgid {msgid!r}: {placeholders(cell)} != {want}")
        entries.append((msgid, ctx, [msgid] + cells))
    entries.sort(key=lambda e: (e[0], e[1]))
    return locales, entries


def write_split(locales, entries, dest):
    """One runtime locale file per language: header `msgid<TAB>ctx<TAB><code>`, then every row (empty = fallback)."""
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=True)
    for col, loc in enumerate(locales):
        lines = [f"msgid\tctx\t{loc}"]
        lines.extend(
            "\t".join((tsv_escape(m), tsv_escape(c), tsv_escape(v[col + 1]))) for m, c, v in entries
        )
        (dest / f"{loc}.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")


def main():
    args, split_dir = [], None
    i = 0
    while i < len(sys.argv[1:]):
        arg = sys.argv[1:][i]
        if arg == "--split-dir":
            i += 1
            if i >= len(sys.argv[1:]):
                sys.exit("usage: gen_ui_strings.py <strings.tsv> --split-dir DIR")
            split_dir = Path(sys.argv[1:][i])
        else:
            args.append(arg)
        i += 1
    if len(args) != 1 or not split_dir:
        sys.exit("usage: gen_ui_strings.py <strings.tsv> --split-dir DIR")
    locales, entries = parse_catalog(Path(args[0]))
    write_split(locales, entries, split_dir)


if __name__ == "__main__":
    main()