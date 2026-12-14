"""Release packages copy the English catalog and optional reviewed translations."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "package"))
from bundle_subtitles import bundle_subtitles


class SubtitleBundleTest(unittest.TestCase):
    def test_copies_catalogs_beside_executable_in_translations(self):
        with tempfile.TemporaryDirectory() as work:
            source = Path(work) / "source"
            destination = Path(work) / "bin"
            source.mkdir()
            (source / "english-subtitles.tsv").write_text("English fixture", encoding="utf-8")
            (source / "french-subtitles.tsv").write_text("French fixture", encoding="utf-8")
            (source / "english-voice-matches.tsv").write_text("Voice fingerprints", encoding="utf-8")
            (source / "draft.tsv").write_text("Unrelated fixture", encoding="utf-8")

            bundle_subtitles(source, destination)

            catalogs = destination / "translations"
            self.assertEqual(sorted(p.name for p in catalogs.iterdir()),
                             ["english-subtitles.tsv", "english-voice-matches.tsv", "french-subtitles.tsv"])
            self.assertEqual((catalogs / "french-subtitles.tsv").read_text(encoding="utf-8"), "French fixture")

    def test_english_catalog_is_required(self):
        with tempfile.TemporaryDirectory() as work:
            with self.assertRaisesRegex(FileNotFoundError, "english-subtitles.tsv"):
                bundle_subtitles(work, Path(work) / "bin")
