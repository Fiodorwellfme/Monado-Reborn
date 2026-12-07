# Japanese gameplay subtitles

More_Subs adds localized captions for matched Japanese gameplay voice clips.
Party dialogue uses the game's notification text and identifies the speaker
with a round portrait where available. English audio continues through the
regular audio path.

Generate the caption catalog locally using your own extracted copy of the
game and a reviewed UTF-8 TSV with the columns `media_id`, `speaker`, and
`text`. Use the Japanese media ID and a translation of the Japanese line.
The speaker column may be empty when the speaker is unknown.

```sh
python3 tools/media/japanese_voice.py /path/to/romfs/sound/jp.pck generated/subtitles \
  --reviewed /path/to/reviewed-captions.tsv
```

Release packages include the English catalog in the `translations/` folder
beside the executable. Select Japanese voices in the game to use these
captions. When a catalog exists for the configured game text language,
Monado uses it. Otherwise it uses the English catalog.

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
