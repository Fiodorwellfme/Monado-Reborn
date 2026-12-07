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

Place the resulting catalog beside `xcde.ini` in the Monado data directory.
Name it for the language of your reviewed lines so Monado can select it from
the game text language on launch.

| Game text language | Catalog filename |
| --- | --- |
| English | `japanese-subtitles.tsv` |
| Spanish | `japanese-subtitles.es.tsv` |
| French | `japanese-subtitles.fr.tsv` |
| German | `japanese-subtitles.de.tsv` |
| Italian | `japanese-subtitles.it.tsv` |
| Japanese | `japanese-subtitles.ja.tsv` |
| Korean | `japanese-subtitles.ko.tsv` |
| Simplified Chinese | `japanese-subtitles.zh-Hans.tsv` |
| Traditional Chinese | `japanese-subtitles.zh-Hant.tsv` |

Select your game text language in the launcher and Japanese voices in the
game’s sound settings. Restart Monado after adding or editing a catalog.
A locale without a local catalog uses the game's regular subtitle behavior.
