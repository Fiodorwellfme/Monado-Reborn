"""Source-level checks for the embedded UI catalog (translations/ui/strings.tsv).

The catalog is keyed by the English msgid; es/ja are columns in runtime/ui_locale.h enum order. These checks keep
the catalog, the registry and the call sites in sync: every literal passed to T()/xcde_ui_text() must be a catalog
msgid, every catalog msgid must still be referenced by the UI sources, placeholders must match the msgid, and the
shipped locales (es, ja) must be complete - a missing cell falls back to English at runtime, which is exactly the
silent failure this test exists to prevent for the locales we ship.
"""
import ast
import importlib.util
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
CATALOG = ROOT / "translations/ui/strings.tsv"
LOCALE_H = ROOT / "runtime/ui_locale.h"
GEN = ROOT / "tools/build/gen_ui_strings.py"

# UI sources whose string literals feed (or are fed by) the catalog.
SOURCES = [
    "tools/launcher/launcher.cpp",
    "tools/saveeditor/save_editor.cpp",
    "runtime/ui/menu_vk.cpp",
    "runtime/ui/perf_overlay.h",
    "runtime/ui/quality_controls.h",
    "runtime/ui/cheats_controls.h",
    "runtime/ui/gpu_picker.h",
    "runtime/ui/hud_scale_preview.h",
    "runtime/ui/hud_preview_samples.h",
    "runtime/graphics_options.h",
    "runtime/grass_lod.h",
    "runtime/dpad_actions.h",
    "runtime/hotkeys.h",
    "runtime/nvn/vulkan/dlss.cpp",
    "runtime/nvn/vulkan/device.c",
    "runtime/hle/input.c",
]
# Literals that are deliberately not catalog msgids (identity passthroughs).
UNTRANSLATED_OK = {"Audio", "%s", "en"}
PARTIAL_LOCALES = set()  # locales allowed to be incomplete (fall back to English); shipped ones stay complete

_spec = importlib.util.spec_from_file_location("gen_ui_strings", GEN)
gen_ui_strings = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gen_ui_strings)


def unescape(cell):
    return gen_ui_strings.unescape(cell)


def read_catalog():
    lines = CATALOG.read_text(encoding="utf-8").splitlines()
    rows = [ln for ln in lines if ln.strip() and not ln.startswith("# ")]
    header = rows[0].split("\t")
    entries = []
    for ln in rows[1:]:
        cells = ln.split("\t")
        assert len(cells) == len(header), f"bad column count: {ln[:80]!r}"
        entries.append([unescape(c) for c in cells])
    return header, entries


def registry_codes():
    text = LOCALE_H.read_text(encoding="utf-8")
    m = re.search(r"xcde_ui_codes\[[^\]]*\] = \{([^}]*)\}", text)
    assert m, "xcde_ui_codes not found in ui_locale.h"
    return re.findall(r'"([^"]+)"', m.group(1))


LIT_SEQ = r'((?:"(?:\\.|[^"\\])*"\s*)+)'


def strip_comments(source):
    """Blank out // and /* */ comments (preserving strings, char literals and positions) so quotes inside
    comments cannot desync the literal tokenizer."""
    out, i, state = [], 0, None
    while i < len(source):
        c = source[i]
        nxt = source[i + 1] if i + 1 < len(source) else ""
        if state is None:
            if c == "/" and nxt == "/":
                state, i = "line", i + 2
                out.append("  ")
                continue
            if c == "/" and nxt == "*":
                state, i = "block", i + 2
                out.append("  ")
                continue
            state = "str" if c == '"' else "chr" if c == "'" else None
            out.append(c)
            i += 1
        elif state in ("str", "chr"):
            out.append(c)
            if c == "\\" and i + 1 < len(source):
                out.append(source[i + 1])
                i += 2
                continue
            if (state == "str" and c == '"') or (state == "chr" and c == "'"):
                state = None
            i += 1
        elif state == "line":
            if c == "\n":
                state = None
                out.append(c)
            else:
                out.append(" ")
            i += 1
        else:  # block comment
            if c == "*" and nxt == "/":
                state = None
                out.append("  ")
                i += 2
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
    return "".join(out)


def literal_values(source):
    """Every string value the source can hand to the catalog: individual literals, adjacent-literal runs
    joined, and the pieces of NUL-joined combo lists ("a\\0b\\0")."""
    values = set()
    tokens = []
    for m in re.finditer(r'"(?:\\.|[^"\\])*"', source):
        try:
            tokens.append((m.start(), m.end(), ast.literal_eval(m.group(0))))
        except Exception:
            pass
    for start, end, value in tokens:
        values.add(value)
        values.update(value.split("\0"))
    for (s0, e0, v0), (s1, _e1, v1) in zip(tokens, tokens[1:]):
        if not source[e0:s1].strip():  # (adjacent literals: only whitespace between them)
            values.add(v0 + v1)
    return values


class UiCatalog(unittest.TestCase):
    def test_header_matches_registry(self):
        header, _ = read_catalog()
        self.assertEqual(["msgid", "ctx"] + registry_codes()[1:], header)

    def test_keys_unique_and_placeholders_match(self):
        _header, entries = read_catalog()
        seen = set()
        for msgid, ctx, *locales in entries:
            self.assertTrue(msgid, "empty msgid")
            self.assertNotIn((msgid, ctx), seen)
            seen.add((msgid, ctx))
            want = gen_ui_strings.placeholders(msgid)
            for cell in locales:
                if not cell:
                    continue  # (an empty cell falls back to the English msgid, placeholders and all)
                self.assertEqual(want, gen_ui_strings.placeholders(cell),
                                 f"placeholder mismatch for {msgid!r}")

    def test_lookup_resolves_every_entry(self):
        # The runtime lookup (runtime/ui/i18n.h) binary-searches the loaded entries with strcmp, which stops
        # at the first embedded NUL. A NUL-joined list msgid whose first item is also a bare msgid therefore
        # collides with it ("Quality" vs "Quality\0Balanced\0...") unless ctx distinguishes the entries:
        # the preset combo resolved to the bare entry and walked into adjacent literals. Simulate the C
        # search over the runtime (msgid, ctx) order and require every entry to resolve to itself.
        _header, raw = read_catalog()
        entries = sorted(((e[0], e[1]) for e in raw), key=lambda e: (e[0].split("\0")[0], e[1], e[0]))

        def ccmp(a, b):
            ba, bb = a.encode() + b"\0", b.encode() + b"\0"
            for x, y in zip(ba, bb):
                if x != y:
                    return -1 if x < y else 1
                if x == 0:
                    return 0
            return 0

        def search(msgid, ctx):
            lo, hi = 0, len(entries) - 1
            while lo <= hi:
                mid = (lo + hi) // 2
                c = ccmp(msgid, entries[mid][0]) or ccmp(ctx, entries[mid][1])
                if c == 0:
                    return mid
                if c < 0:
                    hi = mid - 1
                else:
                    lo = mid + 1
            return -1

        for i, (msgid, ctx) in enumerate(entries):
            self.assertEqual(i, search(msgid, ctx),
                             f"lookup of {msgid[:40]!r} (ctx={ctx!r}) resolves to a different entry")

    def test_shipped_locales_are_complete(self):
        header, entries = read_catalog()
        for col, locale in enumerate(header[2:], start=2):
            if locale in PARTIAL_LOCALES:
                continue
            missing = [e[0] for e in entries if not e[col]]
            self.assertEqual([], missing, f"locale {locale} is incomplete ({len(missing)} missing)")

    def test_every_lookup_literal_is_in_the_catalog(self):
        _header, entries = read_catalog()
        msgids = {e[0] for e in entries}
        patterns = [
            re.compile(r"\bT\s*\(\s*" + LIT_SEQ + r"\s*\)"),                                  # T("…")
            re.compile(r"xcde_ui_text(?:_ctx)?\s*\(\s*[^,()]+,\s*" + LIT_SEQ),               # xcde_ui_text(lang, "…")
        ]
        for rel in SOURCES:
            source = strip_comments((ROOT / rel).read_text(encoding="utf-8"))
            for pat in patterns:
                for m in pat.finditer(source):
                    value = "".join(ast.literal_eval(x) for x in re.findall(r'"(?:\\.|[^"\\])*"', m.group(1)))
                    if value not in msgids and value not in UNTRANSLATED_OK:
                        self.fail(f"{rel}: lookup of non-catalog string {value[:80]!r}")

    def test_every_catalog_msgid_is_referenced(self):
        _header, entries = read_catalog()
        referenced = set()
        for rel in SOURCES:
            referenced |= literal_values(strip_comments((ROOT / rel).read_text(encoding="utf-8")))
        orphans = sorted({e[0] for e in entries} - referenced - UNTRANSLATED_OK)
        self.assertEqual([], orphans, f"catalog msgids no longer referenced by the UI sources: {orphans[:10]}")

    def test_no_legacy_bilingual_tables(self):
        for rel in ("tools/launcher/launcher.cpp", "runtime/ui/menu_vk.cpp", "runtime/ui/perf_overlay.h"):
            source = (ROOT / rel).read_text(encoding="utf-8")
            self.assertNotIn("k_en[", source, rel)
            self.assertNotIn("perf_l(", source, rel)

    def test_font_loaders_cover_endonyms_in_every_language(self):
        # The language selector shows each endonym (runtime/ui_locale.h xcde_ui_names) in every UI language, so the
        # merged fallback font must not be gated on the active language: e.g. in English, gating on Japanese left
        # the Japanese entry rendering as "???". Both font loaders merge xcde_ui_endonym_glyph_ranges instead.
        self.assertIn("xcde_ui_endonym_glyph_ranges", LOCALE_H.read_text(encoding="utf-8"))
        launcher = (ROOT / "tools/launcher/launcher.cpp").read_text(encoding="utf-8")
        menu = (ROOT / "runtime/ui/menu_vk.cpp").read_text(encoding="utf-8")
        self.assertIn("xcde_ui_endonym_glyph_ranges", launcher)
        self.assertIn("xcde_ui_endonym_glyph_ranges", menu)
        self.assertNotIn("if (g.ui_lang != XCDE_UI_JA) return;", launcher)  # (the old JA-only gate)
        self.assertNotIn("if (font && g_settings.ui_lang == XCDE_UI_JA)", menu)  # (ditto)
        # (Chinese has no ImGui set that fits Traditional: both loaders merge a CJK fallback over the catalog's own
        # characters, and the zh-TW endonym must merge in non-zh UI too, like the Japanese one above.)
        for source in (launcher, menu):
            self.assertIn("XCDE_UI_ZH_TW", source)
            self.assertIn("XCDE_UI_ZH_CN", source)
            self.assertIn("xcde_ui_glyph_ranges_for_locale(XCDE_UI_ZH_TW", source)
            self.assertIn("xcde_ui_glyph_ranges_for_locale(XCDE_UI_ZH_CN", source)
            self.assertIn("msjh", source)
            self.assertIn("0x0400", source)  # (Cyrillic in the primary ranges, so the Russian endonym renders in every language)
        # (no embedded catalog: runtime/ui/i18n.h reads the locale files, so the direct-compile validation
        # needs no generated ui_strings.h - the Windows CI job - and must not grow one back)
        validate_port = (ROOT / "tools/diag/validate_port.py").read_text(encoding="utf-8")
        self.assertNotIn("ui_strings.h", (ROOT / "runtime/ui/i18n.h").read_text(encoding="utf-8"))
        self.assertNotIn("gen_ui_strings.py", validate_port)

    def test_language_pick_applies_with_the_font_rebuild(self):
        # The launcher rebuilds the font atlas at the top of the frame after g.ui_lang changes. Writing the combo
        # pick straight into g.ui_lang rendered the rest of that frame in the new language with the old atlas (every
        # Japanese glyph as '?', frozen on screen while the rebuild ran). The pick must go to pending_ui_lang and be
        # applied before the fonts_lang rebuild check, so no frame mixes new strings with the old atlas.
        launcher = (ROOT / "tools/launcher/launcher.cpp").read_text(encoding="utf-8")
        self.assertNotIn("ImGui::Combo(lbl, &g.ui_lang, xcde_ui_names", launcher)
        self.assertIn("pending_ui_lang = order[pick]", launcher)  # (the sorted selector maps its pick back to the registry index)
        self.assertIn("xcde_ui_display_order(order)", launcher)
        apply = launcher.index("g.ui_lang = pending_ui_lang")
        rebuild = launcher.index("g.ui_lang != fonts_lang")
        new_frame = launcher.index("ImGui::NewFrame()", rebuild)
        self.assertLess(apply, rebuild)
        self.assertLess(rebuild, new_frame)

    def test_both_loaders_use_the_registry(self):
        for rel in ("tools/launcher/launcher.cpp", "runtime/host/settings_ini.c"):
            source = (ROOT / rel).read_text(encoding="utf-8")
            self.assertIn("xcde_ui_lang_parse", source, rel)
            self.assertIn("xcde_ui_lang_code", source, rel)
            self.assertNotIn('!strcmp(v, "es") ? 0 : 1', source, rel)


if __name__ == "__main__":
    unittest.main()
