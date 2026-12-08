"""Generate the player's 24px Unicode bitmap font from the official Jigmo ZIP."""
import argparse
from array import array
import io
from pathlib import Path
import struct
import sys
import zipfile

from fontTools.ttLib import TTFont
from PIL import Image, ImageDraw, ImageFont

SIZE = 24
MAGIC = b"LRC24U01"


def required_han(unicode_data):
    required = set()
    first = None
    for line in unicode_data.read_text(encoding="utf-8").splitlines():
        number, name, *_ = line.split(";")
        code = int(number, 16)
        if name.startswith("<CJK Ideograph") and name.endswith(", First>"):
            first = code
        elif name.startswith("<CJK Ideograph") and name.endswith(", Last>"):
            if first is None:
                raise ValueError(f"Missing start of Unicode range U+{code:04X}")
            required.update(range(first, code + 1))
            first = None
        elif name.startswith(("CJK UNIFIED IDEOGRAPH-", "CJK COMPATIBILITY IDEOGRAPH-")):
            required.add(code)
    if not required or first is not None:
        raise ValueError("Invalid UnicodeData CJK ranges")
    return required


def raster(font, character):
    image = Image.new("1", (SIZE, SIZE))
    drawing = ImageDraw.Draw(image)
    left, top, right, bottom = drawing.textbbox((0, 0), character, font=font)
    drawing.text(((SIZE - right + left) // 2 - left,
                  (SIZE - bottom + top) // 2 - top), character, fill=1, font=font)
    return image.tobytes()


def build(archive, unicode_data, output):
    required = required_han(unicode_data)
    extras = set(range(0xA0, 0x100)) | set(range(0x2000, 0x2070))
    extras |= set(range(0x3000, 0x3040)) | set(range(0xFF00, 0xFFEF + 1))
    fonts = []
    coverage = {}
    with zipfile.ZipFile(archive) as source:
        filenames = sorted((name for name in source.namelist()
                            if Path(name).name.lower() in ("jigmo.ttf", "jigmo2.ttf", "jigmo3.ttf")),
                           key=lambda name: Path(name).name)
        if len(filenames) != 3:
            raise ValueError("Expected Jigmo.ttf, Jigmo2.ttf and Jigmo3.ttf")
        for name in filenames:
            binary = source.read(name)
            with TTFont(io.BytesIO(binary), lazy=True) as ttf:
                cmap = ttf.getBestCmap()
                for code in (required | extras).intersection(cmap):
                    if cmap[code] != ".notdef":
                        coverage.setdefault(code, len(fonts))
            fonts.append(ImageFont.truetype(io.BytesIO(binary), 22))
    missing = required - coverage.keys()
    if missing:
        raise ValueError(f"Font lacks {len(missing)} Unicode Han glyphs, first: {sorted(missing)[:10]}")

    slots = max(coverage) + 1
    offsets = array("I", [0]) * slots
    payload_base = 12 + slots * 4
    building = output.with_suffix(".tmp")
    with building.open("wb") as handle:
        handle.seek(payload_base)
        for code in sorted(coverage):
            glyph = raster(fonts[coverage[code]], chr(code))
            if code in required and not any(glyph):
                raise ValueError(f"Blank Han glyph U+{code:04X}")
            offsets[code] = handle.tell()
            handle.write(glyph)
        handle.seek(0)
        handle.write(MAGIC + struct.pack("<I", slots))
        if sys.byteorder != "little":
            offsets.byteswap()
        handle.write(offsets.tobytes())
    building.replace(output)
    print(f"{len(required):,} Unicode Han glyphs and {len(coverage) - len(required):,} extras")
    print(f"{output.stat().st_size:,} bytes: {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jigmo_zip", type=Path)
    parser.add_argument("unicode_data", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build(args.jigmo_zip, args.unicode_data, args.output)


if __name__ == "__main__":
    main()
