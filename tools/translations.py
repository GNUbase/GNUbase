# SPDX-License-Identifier: GPL-3.0-or-later
"""Brings a translation of the UI up to date with the English texts (docs/features/localization.md, "Translations").

Usage: python tools/translations.py <language>

<language> is a file name in resources/strings without .json, such as de; a new one makes the file. Rewrites the file in
the order of en.json without the texts that English no longer has, and prints the texts that aren't translated yet as
JSON, with their ids, to be translated and pasted into the file. Run it again then: it puts them in their places.
"""

import json
import re
import sys
from pathlib import Path


def update(english, translation):
    """The translation in English's order without stale ids, and the English texts it lacks."""
    kept = {key: translation[key] for key in english if key in translation}
    missing = {key: text for key, text in english.items() if key not in translation}
    return kept, missing


def write(path, texts):
    path.write_text(json.dumps(texts, ensure_ascii=False, indent="\t") + "\n", encoding="utf-8", newline="\n")


def main(arguments, folder=Path(__file__).resolve().parent.parent / "resources" / "strings"):
    if len(arguments) != 1 or not re.fullmatch(r"[a-z]{2,3}(-[A-Za-z0-9]+)*", arguments[0]) or arguments[0] == "en":
        sys.exit(__doc__)
    path = folder / (arguments[0] + ".json")
    english = json.loads((folder / "en.json").read_text(encoding="utf-8"))
    translation = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
    kept, missing = update(english, translation)
    write(path, kept)
    print(json.dumps(missing, ensure_ascii=False, indent="\t"))
    print(f"{len(kept)} of {len(english)} texts translated, {len(translation) - len(kept)} removed", file=sys.stderr)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    main(sys.argv[1:])
