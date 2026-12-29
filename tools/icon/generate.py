#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes the program icon's files in resources/icon/ from art/icon/programicon.png.

  python tools/icon/generate.py

Run it after the artwork changed and commit the files with it (Git LFS). Needs Pillow (pip install pillow).

- gnubase.ico, the Windows executable's icon (src/app/gnubase.rc), in every size Windows shows at 100 % to 200 % scale.
- gnubase.png, the windows' icon on Linux and the Dock's on macOS (ui::SdlWindowSystem::loadIcon).
"""

import io
import struct
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
ICO_SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)
PNG_SIZE = 256


def scaled(artwork, size):
    return artwork.resize((size, size), Image.Resampling.LANCZOS)


def bitmap(image):
    """The picture as an icon's bitmap: BGRA rows from the bottom, then an empty mask, as alpha says what shows."""
    width, height = image.size
    pixels = image.transpose(Image.Transpose.FLIP_TOP_BOTTOM).tobytes("raw", "BGRA")
    mask = bytes((width + 31) // 32 * 4 * height)
    return struct.pack("<IiiHHIIiiII", 40, width, height * 2, 1, 32, 0, len(pixels), 0, 0, 0, 0) + pixels + mask


def png(image):
    file = io.BytesIO()
    image.save(file, "PNG", optimize=True)
    return file.getvalue()


def ico(artwork):
    # Only the largest is a PNG file: some programs can't read a smaller one that is.
    pictures = [(size, (png if size >= 256 else bitmap)(scaled(artwork, size))) for size in ICO_SIZES]
    entries = b""
    offset = 6 + 16 * len(pictures)
    for size, data in pictures:
        entries += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    return struct.pack("<HHH", 0, 1, len(pictures)) + entries + b"".join(data for _, data in pictures)


def main():
    artwork = Image.open(ROOT / "art/icon/programicon.png").convert("RGBA")
    folder = ROOT / "resources/icon"
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "gnubase.ico").write_bytes(ico(artwork))
    (folder / "gnubase.png").write_bytes(png(scaled(artwork, PNG_SIZE)))


if __name__ == "__main__":
    main()
