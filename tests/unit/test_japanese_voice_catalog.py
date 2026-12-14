"""Catalog generation uses synthetic packet data and preserves localized captions."""

import io
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "media"))
import japanese_voice


def voice_fixture():
    header = bytearray(68)
    header[:4] = b"RIFF"
    header[8:16] = b"WAVEfmt "
    header[60:64] = b"data"
    struct.pack_into("<I", header, 16, 40)
    struct.pack_into("<H", header, 20, 0x3039)
    struct.pack_into("<I", header, 44, 48000)
    struct.pack_into("<I", header, 64, 80)
    return bytes(header) + b"".join(struct.pack(">II", 32, 0) + bytes([value]) * 32 for value in (1, 2))


class VoiceCatalogTest(unittest.TestCase):
    def test_opus_signature_skips_padded_metadata_before_data(self):
        clip = voice_fixture()
        with_metadata = clip[:60] + b"JUNK" + struct.pack("<I", 3) + b"abc\0" + clip[60:]
        self.assertEqual(
            japanese_voice.opus_signature(io.BytesIO(with_metadata), (0, len(with_metadata))),
            japanese_voice.opus_signature(io.BytesIO(clip), (0, len(clip))),
        )

    def test_localized_catalog_uses_the_same_signatures(self):
        clip = voice_fixture()
        with tempfile.TemporaryDirectory() as root:
            work = Path(root)
            signatures = []
            for locale, body in (("en-US", "We won!"), ("ko", "우리가 이겼어!"), ("ja", "勝った！")):
                review = work / f"{locale}.tsv"
                review.write_text(f"media_id\tspeaker\ttext\n10\tShulk\t{body}\n", encoding="utf-8")
                output = work / f"catalog-{locale}.tsv"
                japanese_voice.write_catalog(io.BytesIO(clip), {10: (0, len(clip))}, [review], output)
                *key, caption = output.read_text(encoding="utf-8").rstrip("\n").split("\t")
                self.assertEqual(caption, f"Shulk: {body}")
                signatures.append(key)
            self.assertEqual(signatures, [signatures[0]] * len(signatures))
            self.assertEqual(signatures[0][2:], ["10", "1000"])

    def test_ambiguous_audio_cannot_select_the_wrong_caption(self):
        clip = voice_fixture()
        with tempfile.TemporaryDirectory() as root:
            review = Path(root) / "review.tsv"
            review.write_text("media_id\ttext\n10\tWe won!\n", encoding="utf-8")
            output = Path(root) / "catalog.tsv"
            with self.assertRaisesRegex(ValueError, "no unique supported Opus signature"):
                japanese_voice.write_catalog(
                    io.BytesIO(clip * 2), {10: (0, len(clip)), 20: (len(clip), len(clip))}, [review], output
                )
            self.assertFalse(output.exists())
