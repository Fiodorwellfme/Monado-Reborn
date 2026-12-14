"""Copy reviewed caption catalog files beside the packaged executable."""

from pathlib import Path
import shutil


def bundle_subtitles(source, destination):
    source, destination = Path(source), Path(destination) / "translations"
    if not (source / "english-subtitles.tsv").is_file():
        raise FileNotFoundError("translations/english-subtitles.tsv is required")
    destination.mkdir(parents=True, exist_ok=True)
    catalogs = sorted(source.glob("*-subtitles.tsv"))
    for catalog in [*catalogs, source / "english-voice-matches.tsv"]:
        if catalog.is_file():
            shutil.copy2(catalog, destination / catalog.name)
