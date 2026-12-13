# UI translations (launcher, F1 menu, performance overlay)

`strings.tsv` is the single catalog for every user-facing string of the
launcher (`tools/launcher/launcher.cpp`), the in-game F1 menu and
performance overlay (`runtime/ui/`), and the shared controls both use
(graphics options, cheats, GPU picker). Nothing is embedded: at build
time `tools/build/gen_ui_strings.py` splits the catalog into one runtime
file per locale (`<code>.tsv`), and both binaries load those files at
startup - `$XCDE_UI_LOCALE_DIR`, then `translations/ui` in the working
directory, then beside the executable (`build/translations/ui` in a dev
build, `translations/ui` at a portable package root) - so a community
translation ships as a file copy, with no new binary release. Missing
rows (and English itself) fall back to the English msgid; rows whose
placeholders do not match the msgid are skipped.

## Format

Tab-separated, one row per string, sorted by msgid:

```
msgid<TAB>ctx<TAB>es<TAB>ja
```

- **msgid** - the English source string, exactly as passed to `T()` /
  `xcde_ui_text()` in the code. This is the identity of the row: renaming
  the English text in code without updating the row orphans its translations
  (`tests/unit/test_ui_i18n.py` fails on orphans and on lookups with no row).
- **ctx** - usually empty. Only for the rare English string that needs a
  different translation in one context (e.g. `Back` as a button vs. `Back`
  as a movement bind: `xcde_ui_text_ctx(lang, "Back", "bind")`).
- One column per locale, in the order of `runtime/ui_locale.h`
  (`XCDE_UI_*` enum / `xcde_ui_codes`). An empty cell falls back to English.
- Escapes inside cells: `\n` newline, `\t` tab, `\0` NUL (for the
  NUL-separated combo item lists), `\\` backslash. Everything else is
  literal UTF-8 - do not strip leading/trailing spaces, they are significant
  in a few strings.
- Lines starting with `# ` are comments. A `#` at the very start of a msgid
  (`##Preview scene`) is fine.

Placeholders (`%d`, `%s`, `%llu`, `%.1f`, `%%`, ...) must match the msgid
exactly in every locale - same specs, same order. The generator refuses to
build otherwise. There is no plural engine and no positional reordering:
if a language needs a different word order or plural form, the call site
needs separate msgids per branch (as the time-left strings already do).

## Translating / adding a language

1. Fill the new column (or start one): every row needs a cell; shipped
   locales are kept at 100% by `test_ui_i18n.py` (add the locale to
   `PARTIAL_LOCALES` there only if it intentionally ships incomplete).
   The build then splits the column into `<code>.tsv`; an updated
   translation can also be hotfixed player-side by editing that file in
   the install's `translations/ui` folder and restarting - the loader
   re-reads it at every start.
2. Register the locale in `runtime/ui_locale.h`: enum entry, code
   (`launcher_lang` value in `xcde.ini`) and endonym for the selector.
   The TSV column order must match the enum order (the test checks).
3. Make sure both font loaders cover the script: glyph ranges plus a
   fallback font for CJK (`launcher_fonts` in the launcher,
   `overlay_build_fonts` in the F1 menu). Base Latin fonts (Segoe UI,
   Noto Sans) have no CJK; ImGui's stb_truetype also cannot rasterize
   CFF fonts, which `xcde_ui_font_is_truetype()` filters out. The
   fallback is merged in every UI language (full range for the active
   language, just `xcde_ui_endonym_glyph_ranges()` otherwise) so the
   selector endonyms render everywhere - never gate it on the active
   language only, or e.g. 日本語 shows as "???" in English. For
   Chinese there is no suitable built-in ImGui set (Simplified-only or
   ~21000 glyphs), so the merged range is the catalog column's own
   characters via `xcde_ui_glyph_ranges_for_locale()` in
   `runtime/ui/i18n.h`.

Notes:

- Game text language (the Switch `language=` setting) and voice subtitles
  (`translations/*-subtitles.tsv`) are separate systems; this catalog is
  only Monado's own UI.
- Logs and diagnostics stay English. Only player-facing UI strings belong here.
- Right-to-left scripts (Arabic, Hebrew...) are not supported yet: Dear
  ImGui has no text shaping/bidi. Registering one needs that work first.
