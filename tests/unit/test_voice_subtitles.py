"""Check the packaged catalogs and exercise both audio tracks with synthetic packets."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "package"))
sys.path.insert(0, str(ROOT / "tools" / "media"))
from bundle_subtitles import bundle_subtitles
from japanese_voice import packet_hash


class VoiceSubtitlesTest(unittest.TestCase):
    def test_release_catalogs_match_each_voice_track(self):
        def rows(path):
            return [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()]

        with tempfile.TemporaryDirectory() as work:
            bundle_subtitles(ROOT / "translations", work)
            directory = Path(work) / "translations"
            japanese = [r[:4] for r in rows(directory / "english-subtitles.tsv")]
            english = rows(directory / "english-voice-matches.tsv")
            self.assertCountEqual([r[2] for r in japanese], [r[2] for r in english])
            signatures = {(r[0], r[1]) for r in japanese + english}
            self.assertEqual(len(signatures), len(japanese) + len(english))
            for language in ("english", "spanish", "french", "german", "italian", "japanese",
                             "korean", "simplified-chinese", "traditional-chinese"):
                for suffix, reference in (("-subtitles.tsv", japanese), ("-dub-subtitles.tsv", english)):
                    with self.subTest(catalog=language + suffix):
                        catalog = rows(directory / (language + suffix))
                        self.assertCountEqual([r[:4] for r in catalog], reference)
                        self.assertTrue(all(len(r) == 5 and r[4].strip() for r in catalog))

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("clang") and
                         shutil.which("pkg-config"), "requires Linux, clang and pkg-config")
    def test_each_dub_falls_back_independently(self):
        flags = subprocess.run(["pkg-config", "--cflags", "--libs", "sdl3", "opus"],
                               capture_output=True, text=True)
        if flags.returncode:
            self.skipTest("requires SDL3 and Opus development files")

        def signature(n):
            return f"{packet_hash(bytes([n]) * 32):016x}\t{packet_hash(bytes([n+1]) * 32):016x}"

        with tempfile.TemporaryDirectory() as work:
            directory = Path(work) / "translations"
            directory.mkdir()
            ja = [f"{signature(1)}\t10\t1400", f"{signature(3)}\t20\t1600"]
            en = [f"{signature(5)}\t10\t1700", f"{signature(7)}\t20\t1800"]
            files = {
                "english-subtitles.tsv": [ja[0] + "\tJA1", ja[1] + "\tJA2"],
                "english-voice-matches.tsv": en,
                "english-dub-subtitles.tsv": [en[0] + "\tEN1", en[1] + "\tEN2"],
                "french-subtitles.tsv": [ja[0] + "\tFR-JA1"],
                "french-dub-subtitles.tsv": [en[1] + "\tFR-EN2"],
            }
            for name, lines in files.items():
                (directory / name).write_text("\n".join(lines) + "\n", encoding="utf-8")
            exe = Path(work) / "test_voice"
            subprocess.run(["clang", "-O1", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                            "-Iruntime", "-Iruntime/nvn", "-Ithird_party", "tests/native/test_voice_subtitles.c",
                            *flags.stdout.split(), "-pthread", "-o", str(exe)], cwd=ROOT, check=True)
            subprocess.run([exe], cwd=work, env=dict(os.environ, LARECOMP_DATA_ROOT=work), check=True)
