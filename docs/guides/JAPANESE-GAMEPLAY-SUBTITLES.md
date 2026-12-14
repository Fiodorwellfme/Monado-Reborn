# Battle and overworld subtitles

Turn on **Battle/Overworld subtitles** in the Audio menu to show captions for
matched clips in either the English or Japanese voice track. Party dialogue uses
the game's notification text and identifies the speaker with a round portrait
where available.

Generate the caption catalog locally using your own extracted copy of the
game and a reviewed UTF-8 TSV with the columns `media_id`, `speaker`, and
`text`. Use the Japanese media ID and a translation of the Japanese line.
The speaker column may be empty when the speaker is unknown.

```sh
python3 tools/media/japanese_voice.py /path/to/romfs/sound/jp.pck generated/subtitles \
  --reviewed /path/to/reviewed-captions.tsv
```

Release packages include the English text catalog and the English voice
fingerprints in the `translations/` folder beside the executable. Monado uses
the catalog for the configured game text language and falls back to English
for any missing caption. The shared English catalog is the default for both
voice tracks.

A reviewed English dub catalog can be added as
`translations/english-dub-subtitles.tsv`. Each row contains the four
tab-separated fields from the matching row in `english-voice-matches.tsv`,
followed by a tab and the reviewed caption. Only add rows with reviewed text.
The override applies to English voice clips when the game uses the English
subtitle catalog for that line, including as a fallback for a missing
translation.

Regenerate the English voice fingerprints after changing which clips the
English catalog covers. Use the same extracted game files used for the catalog.

```sh
python3 tools/media/japanese_voice.py /path/to/romfs/sound/jp.pck generated/subtitles \
  --english /path/to/romfs/sound/en.pck \
  --english-matches translations/english-subtitles.tsv
```

To add a language to a release, generate its catalog with the command above
and place it under the repository's `translations/` folder. Both release
packagers copy all `*-subtitles.tsv` files from that folder. Personal
catalogs may also be placed in `translations/` beside `xcde.ini`.

| Game text language | Catalog filename |
| --- | --- |
| English | `english-subtitles.tsv` |
| Spanish | `spanish-subtitles.tsv` |
| French | `french-subtitles.tsv` |
| German | `german-subtitles.tsv` |
| Italian | `italian-subtitles.tsv` |
| Japanese | `japanese-subtitles.tsv` |
| Korean | `korean-subtitles.tsv` |
| Simplified Chinese | `simplified-chinese-subtitles.tsv` |
| Traditional Chinese | `traditional-chinese-subtitles.tsv` |

Monado reads catalogs at launch. Restart after adding a file or changing
the game text language. For compatibility, existing catalogs beside
`xcde.ini` may retain their original names (`japanese-subtitles.tsv` for
English and `japanese-subtitles.<locale>.tsv` for other locales).
