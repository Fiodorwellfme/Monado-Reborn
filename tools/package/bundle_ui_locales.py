"""Write the per-locale UI translation files beside the packaged executable.

The binaries load translations/ui/<code>.tsv at runtime (runtime/ui/i18n.h; nothing is embedded),
so updated community translations ship as file copies, without a new binary release. The files are
generated from translations/ui/strings.tsv (the canonical catalog).
"""
import subprocess
import sys
from pathlib import Path


def bundle_ui_locales(destination):
    destination = Path(destination)
    root = Path(__file__).resolve().parents[2]
    destination.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [sys.executable, str(root / "tools/build/gen_ui_strings.py"),
         str(root / "translations/ui/strings.tsv"), "--split-dir", str(destination)],
        check=True)
