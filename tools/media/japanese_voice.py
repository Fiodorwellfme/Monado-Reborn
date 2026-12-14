"""Decode XCDE's Japanese voice package and optionally draft English subtitles."""

import argparse
from collections import Counter
import csv
import struct
import subprocess
import tempfile
from pathlib import Path


def voice_package(package, size, language=b"jp"):
    header = package.read(28)
    if len(header) != 28:
        raise ValueError("Truncated AKPK header")
    magic, header_size, version, languages, banks, streams, external = struct.unpack("<4s6I", header)
    header_end = 8 + header_size
    if (magic, version) != (b"AKPK", 1) or header_end != 28 + languages + banks + streams + external:
        raise ValueError("Unsupported AKPK header")
    if header_end > size or languages < 4 or streams < 4:
        raise ValueError("Truncated AKPK header")

    language_table = package.read(languages)
    count, = struct.unpack_from("<I", language_table)
    if 4 + count * 8 > languages:
        raise ValueError("Invalid AKPK language table")
    language_ids = set()
    for offset, language_id in struct.iter_unpack("<II", language_table[4:4 + count * 8]):
        if not 4 + count * 8 <= offset < languages:
            raise ValueError("Invalid AKPK language offset")
        if language_table[offset:].split(b"\0", 1)[0] == language:
            language_ids.add(language_id)
    if not language_ids:
        raise ValueError(f"AKPK language table has no {language.decode()} entry")

    count, = struct.unpack("<I", package.read(4))
    if banks != 4 + count * 20 or count != 1:
        raise ValueError("Expected one localized AKPK sound bank")
    bank_id, block_size, bank_length, block, _ = struct.unpack("<5I", package.read(20))
    bank_offset = block_size * block
    if bank_offset < header_end or bank_offset + bank_length > size:
        raise ValueError("Invalid localized sound bank range")

    package.seek(28 + languages + banks)
    count, = struct.unpack("<I", package.read(4))
    if streams != 4 + count * 20:
        raise ValueError("Unsupported AKPK stream table")

    media = {}
    for media_id, block_size, length, block, language_id in struct.iter_unpack(
        "<5I", package.read(count * 20)
    ):
        if language_id not in language_ids:
            continue
        offset = block_size * block
        if offset < header_end or length < 12 or offset + length > size or media_id in media:
            raise ValueError(f"Invalid stream entry for media {media_id}")
        media[media_id] = (offset, length)
    return media, (bank_id, bank_offset, bank_length)


def bank_sources(package, region, media):
    _, offset, size = region
    package.seek(offset)
    data = package.read(size)
    cursor = 0
    while cursor + 8 <= size:
        tag, length = struct.unpack_from("<4sI", data, cursor)
        cursor += 8
        end = cursor + length
        if end > size:
            break
        if tag != b"HIRC":
            cursor = end
            continue
        count, = struct.unpack_from("<I", data, cursor)
        cursor += 4
        sounds = {}
        for _ in range(count):
            if cursor + 9 > end:
                raise ValueError("Truncated Wwise object table")
            kind, length, object_id = struct.unpack_from("<BII", data, cursor)
            if length < 4 or cursor + length + 5 > end:
                raise ValueError("Invalid Wwise object length")
            if kind == 2 and length >= 13:
                source, = struct.unpack_from("<I", data, cursor + 14)
                if source in media:
                    sounds[object_id] = source
            cursor += length + 5
        return sounds
    raise ValueError("No Wwise object table in localized bank")


def english_media_ids(package, bank, media, english):
    localized = bank_sources(package, bank, media)
    english_media, english_bank = voice_package(english, Path(english.name).stat().st_size, b"en")
    if bank[0] != english_bank[0]:
        raise ValueError("English and Japanese bank IDs differ")
    sources = bank_sources(english, english_bank, english_media)
    candidates = {}
    for sound, media_id in localized.items():
        if sound in sources:
            candidates.setdefault(media_id, set()).add(sources[sound])
    return english_media, {media_id: next(iter(ids)) for media_id, ids in candidates.items() if len(ids) == 1}


def decode(package, region, media_id, destination, decoder, scratch):
    offset, length = region
    package.seek(offset)
    header = package.read(12)
    if header[:4] != b"RIFF" or header[8:] != b"WAVE":
        raise ValueError(f"Media {media_id} is not a RIFF WAVE stream")
    wem = scratch / f"{media_id}.wem"
    wav = scratch / f"{media_id}.wav"
    with wem.open("wb") as stream:
        stream.write(header)
        stream.write(package.read(length - len(header)))
    subprocess.run([decoder, "-o", str(wav), str(wem)], check=True, stdout=subprocess.DEVNULL)
    wav.replace(destination)
    wem.unlink()


def write_drafts(model_name, clips, dub_clips, output):
    from faster_whisper import WhisperModel

    model = WhisperModel(model_name, device="cpu", compute_type="int8")
    with output.open("x", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, dialect="excel-tab")
        writer.writerow(["media_id", "duration_ms", "japanese_draft", "english_draft", "english_dub_draft"])
        for clip in clips:
            japanese, info = model.transcribe(str(clip), language="ja", task="transcribe")
            japanese_text = "".join(segment.text for segment in japanese).strip()
            english_text = ""
            if japanese_text:
                english, _ = model.transcribe(str(clip), language="ja", task="translate")
                english_text = "".join(segment.text for segment in english).strip()
            dub_text = ""
            if clip.stem in dub_clips:
                dub, _ = model.transcribe(str(dub_clips[clip.stem]), language="en", task="transcribe")
                dub_text = "".join(segment.text for segment in dub).strip()
            writer.writerow([clip.stem, round(info.duration * 1000), japanese_text, english_text, dub_text])
            stream.flush()


def packet_hash(payload):
    value = 14695981039346656037
    for byte in payload[:32]:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def opus_signature(package, region):
    offset, length = region
    package.seek(offset)
    header = package.read(min(length, 60))
    if (
        len(header) != 60
        or header[:4] != b"RIFF"
        or header[8:16] != b"WAVEfmt "
        or struct.unpack_from("<I", header, 16)[0] != 40
        or struct.unpack_from("<H", header, 20)[0] != 0x3039
    ):
        return None
    samples, _, _, seek_size = struct.unpack_from("<4I", header, 44)
    remaining = length - len(header)
    while remaining >= 8:
        kind, chunk_size = struct.unpack("<4sI", package.read(8))
        remaining -= 8
        if chunk_size > remaining:
            return None
        if kind == b"data":
            remaining = chunk_size - seek_size
            break
        padded_size = chunk_size + (chunk_size & 1)
        package.seek(padded_size, 1)
        remaining -= padded_size
    else:
        return None
    if remaining < 0:
        return None
    package.seek(seek_size, 1)
    hashes = []
    for _ in range(2):
        if remaining < 8:
            return None
        payload_size, _ = struct.unpack(">II", package.read(8))
        remaining -= payload_size + 8
        if not 32 <= payload_size <= 1275 or remaining < 0:
            return None
        hashes.append(packet_hash(package.read(payload_size)))
    return tuple(hashes), round(samples / 48)


def read_captions(reviewed, media):
    with reviewed.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream, dialect="excel-tab")
        if reader.fieldnames not in (["media_id", "text"], ["media_id", "speaker", "text"]):
            raise ValueError("Reviewed TSV must have media_id, optional speaker, and text columns")
        text = {}
        for row in reader:
            media_id = int(row["media_id"])
            caption = " ".join((row["text"] or "").split())
            if media_id not in media or media_id in text or not caption:
                raise ValueError(f"Unknown, duplicate or empty caption for media {media_id}")
            speaker = " ".join((row.get("speaker") or "").split())
            if speaker:
                caption = f"{speaker}: {caption}"
            if len(caption.encode("utf-8")) > 500:
                raise ValueError(f"Caption is too long for media {media_id}")
            text[media_id] = caption
    return text


def write_catalog(package, media, reviewed, output):
    text = {}
    for sheet in reviewed:
        text.update(read_captions(sheet, media))

    by_media = {}
    counts = {}
    for media_id, region in media.items():
        result = opus_signature(package, region)
        if result is None:
            continue
        signature, _ = result
        counts[signature] = counts.get(signature, 0) + 1
        if media_id in text:
            by_media[media_id] = result

    catalog = []
    for media_id, caption in text.items():
        result = by_media.get(media_id)
        if result is None or counts[result[0]] != 1 or not 1 <= result[1] <= 60000:
            raise ValueError(f"Media {media_id} has no unique supported Opus signature")
        (first, second), duration_ms = result
        catalog.append(f"{first:016x}\t{second:016x}\t{media_id}\t{duration_ms}\t{caption}\n")
    with output.open("x", encoding="utf-8", newline="") as stream:
        stream.writelines(catalog)


def write_english_matches(package, bank, media, english, catalog, output):
    english_media, pairs = english_media_ids(package, bank, media, english)
    signatures = {mid: opus_signature(english, region) for mid, region in english_media.items()}
    counts = Counter(result[0] for result in signatures.values() if result)
    rows = []
    for line in catalog.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        media_id = int(line.split("\t", 3)[2])
        result = signatures.get(pairs.get(media_id))
        if not result or counts[result[0]] != 1:
            raise ValueError(f"No unique English Opus signature for Japanese media {media_id}")
        (first, second), duration = result
        rows.append(f"{first:016x}\t{second:016x}\t{media_id}\t{duration}\n")
    output.write_text("".join(rows), encoding="utf-8")



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path, help="path to RomFS sound/jp.pck")
    parser.add_argument("output", type=Path, help="output directory for decoded WAV clips")
    parser.add_argument("--id", type=int, action="append", help="decode one media ID, repeatable")
    parser.add_argument("--limit", type=int, help="decode up to this many streams")
    parser.add_argument("--vgmstream", default="vgmstream-cli", help="path to the vgmstream CLI")
    parser.add_argument("--english", type=Path, help="decode matching English dub clips from en.pck")
    parser.add_argument("--model", help="faster-whisper model name or local model directory")
    parser.add_argument("--reviewed", type=Path, action="append",
                        help="build a catalog from reviewed TSVs; later files override earlier entries")
    parser.add_argument("--english-matches", type=Path,
                        help="build English voice fingerprints for an existing runtime subtitle catalog")
    args = parser.parse_args()
    if args.english_matches and (not args.english or args.reviewed or args.id or
                                 args.limit is not None or args.model):
        parser.error("--english-matches requires --english and runs separately from decoding")
    if args.reviewed and (args.id or args.limit is not None or args.model or args.english):
        parser.error("--reviewed is a separate operation")
    if args.limit is not None and args.limit < 1:
        parser.error("--limit must be positive")

    with args.package.open("rb") as package:
        media, bank = voice_package(package, args.package.stat().st_size)
        if args.english_matches:
            args.output.mkdir(parents=True, exist_ok=True)
            with args.english.open("rb") as english:
                write_english_matches(package, bank, media, english, args.english_matches,
                                      args.output / "english-voice-matches.tsv")
            return
        if args.reviewed:
            args.output.mkdir(parents=True, exist_ok=True)
            write_catalog(package, media, args.reviewed, args.output / "japanese-subtitles.tsv")
            return
        ids = list(dict.fromkeys(args.id)) if args.id else list(media)
        missing = set(ids) - media.keys()
        if missing:
            parser.error(f"unknown Japanese media IDs: {sorted(missing)}")
        ids = ids[:args.limit]
        print(f"Selected {len(ids)} of {len(media)} Japanese streams", flush=True)
        args.output.mkdir(parents=True, exist_ok=True)
        clips = []
        with tempfile.TemporaryDirectory(dir=args.output) as directory:
            for media_id in ids:
                clip = args.output / f"{media_id}.wav"
                if not clip.exists():
                    decode(package, media[media_id], media_id, clip, args.vgmstream, Path(directory))
                clips.append(clip)
        dub_clips = {}
        if args.english:
            with args.english.open("rb") as english, tempfile.TemporaryDirectory(dir=args.output) as directory:
                english_media, pairs = english_media_ids(package, bank, media, english)
                for media_id in ids:
                    dub_id = pairs.get(media_id)
                    if dub_id is None:
                        continue
                    dub_clip = args.output / f"en-{dub_id}.wav"
                    if not dub_clip.exists():
                        decode(english, english_media[dub_id], dub_id, dub_clip, args.vgmstream, Path(directory))
                    dub_clips[str(media_id)] = dub_clip
            print(f"Matched {len(dub_clips)} English dub clips", flush=True)
    if args.model:
        write_drafts(args.model, clips, dub_clips, args.output / "subtitle-drafts.tsv")


if __name__ == "__main__":
    main()
