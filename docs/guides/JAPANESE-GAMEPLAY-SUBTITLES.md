# Battle and overworld subtitles

Turn on **Battle/Overworld subtitles** in the Audio menu to show captions for
matched clips in either the English or Japanese voice track. Party dialogue uses
the game's notification text and identifies the speaker with a round portrait
where available.

## Choosing a language

In the launcher, select **Audio & language → Game language**. The launcher
interface language is independent. Auto uses English. Choose English or Japanese
voices in the game. Monado recognizes the audio as it plays, so switching voices
also switches the wording and timing of the captions.

Both release packages include the following files in `translations/`. The
filename prefix is the language you read. The `-dub-` files follow English
audio, even when the text is in another language.

| Game language | Japanese voices | English voices |
| --- | --- | --- |
| English | `english-subtitles.tsv` | `english-dub-subtitles.tsv` |
| Spanish | `spanish-subtitles.tsv` | `spanish-dub-subtitles.tsv` |
| French | `french-subtitles.tsv` | `french-dub-subtitles.tsv` |
| German | `german-subtitles.tsv` | `german-dub-subtitles.tsv` |
| Italian | `italian-subtitles.tsv` | `italian-dub-subtitles.tsv` |
| Japanese | `japanese-subtitles.tsv` | `japanese-dub-subtitles.tsv` |
| Korean | `korean-subtitles.tsv` | `korean-dub-subtitles.tsv` |
| Simplified Chinese | `simplified-chinese-subtitles.tsv` | `simplified-chinese-dub-subtitles.tsv` |
| Traditional Chinese | `traditional-chinese-subtitles.tsv` | `traditional-chinese-dub-subtitles.tsv` |

If a file or line is missing, Monado uses English text for the same voice track.
For older installations without a matching English dub caption, it can still
show the shared caption using `english-voice-matches.tsv`.

## Editing captions

Keep the first four tab-separated fields intact. They contain two audio
fingerprints, the shared media ID and the duration in milliseconds. Edit only
the fifth field, preserving the speaker prefix and separator. Match each row
to the same voice track when translating. The dubs can share a media ID while
using different words, fingerprints and timings.

Both packagers copy `*-subtitles.tsv` files and `english-voice-matches.tsv`
from the repository's `translations/` folder. Personal catalogs can go in
`translations/` beside `xcde.ini`.

Monado reads catalogs at launch. Restart after adding a file or changing
the game text language. For compatibility, existing catalogs beside
`xcde.ini` may retain their original names (`japanese-subtitles.tsv` for
English and `japanese-subtitles.<locale>.tsv` for other locales).

## Generating catalogs

Generate the caption catalog locally using your own extracted copy of the
game and a reviewed UTF-8 TSV with the columns `media_id`, `speaker`, and
`text`. Use the Japanese media ID and a translation of the Japanese line.
The speaker column may be empty when the speaker is unknown.

```sh
python3 tools/media/japanese_voice.py /path/to/romfs/sound/jp.pck generated/subtitles \
  --reviewed /path/to/reviewed-captions.tsv
```

For English audio, append a tab and the caption to each corresponding row of
`english-voice-matches.tsv` and save the result as a separate dub catalog.

Regenerate the English voice fingerprints after changing which clips the
English catalog covers. Use the same extracted game files used for the catalog.

```sh
python3 tools/media/japanese_voice.py /path/to/romfs/sound/jp.pck generated/subtitles \
  --english /path/to/romfs/sound/en.pck \
  --english-matches translations/english-subtitles.tsv
```
