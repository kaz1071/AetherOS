#!/usr/bin/env python3
"""Generate a validated 2-bit Inter glyph atlas for the AetherOS kernel.

The output is verified before it is written to the repository.
"""
import base64
import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

if len(sys.argv) != 3:
    raise SystemExit("usage: generate_font_inter.py FONT.ttf OUTPUT.h")

font_path, output_path = sys.argv[1], Path(sys.argv[2])
glyphs = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ?"
cell_w, cell_h = 14, 18
font = ImageFont.truetype(font_path, 15)

# Google Fonts' Inter variable font exposes Optical Size and Weight axes.
if hasattr(font, "get_variation_axes"):
    axes = font.get_variation_axes()
    values = []
    for axis in axes:
        raw_name = axis.get("name", "")
        name = raw_name.decode("utf-8", "ignore").lower() if isinstance(raw_name, bytes) else raw_name.lower()
        if "optical" in name:
            values.append(14)
        elif "weight" in name:
            values.append(500)
        else:
            values.append(axis.get("default", 0))
    if values:
        font.set_variation_by_axes(values)

rle = bytearray()
offsets = [0]
for ch in glyphs:
    image = Image.new("L", (cell_w, cell_h), 0)
    draw = ImageDraw.Draw(image)
    bounds = draw.textbbox((0, 0), ch, font=font)
    x = (cell_w - (bounds[2] - bounds[0])) // 2 - bounds[0]
    y = (cell_h - (bounds[3] - bounds[1])) // 2 - bounds[1]
    draw.text((x, y), ch, font=font, fill=255)

    coverage = [min(3, (value * 3 + 127) // 255)
                for value in image.get_flattened_data()]
    pixel = 0
    glyph_rle = bytearray()
    while pixel < len(coverage):
        level = coverage[pixel]
        run = 1
        while (pixel + run < len(coverage)
               and coverage[pixel + run] == level and run < 64):
            run += 1
        glyph_rle.append((level << 6) | (run - 1))
        pixel += run

    decoded_pixels = sum((value & 63) + 1 for value in glyph_rle)
    if decoded_pixels != cell_w * cell_h:
        raise SystemExit(f"invalid glyph {ch!r}: {decoded_pixels} pixels")
    rle.extend(glyph_rle)
    offsets.append(len(rle))

encoded = base64.b64encode(rle).decode("ascii")
# Verify the exact serialized representation, not just the in-memory source.
decoded = base64.b64decode(encoded, validate=True)
if decoded != rle or offsets[-1] != len(decoded):
    raise SystemExit("atlas serialization verification failed")
for index in range(len(glyphs)):
    count = sum((value & 63) + 1
                for value in decoded[offsets[index]:offsets[index + 1]])
    if count != cell_w * cell_h:
        raise SystemExit(f"serialized glyph {index} failed validation")

header = (
    "#ifndef AETHEROS_FONT_INTER_H\n"
    "#define AETHEROS_FONT_INTER_H\n"
    "#include <stdint.h>\n"
    f"#define FONT_INTER_RLE_SIZE {len(rle)}u\n"
    f"#define FONT_INTER_GLYPH_COUNT {len(glyphs)}u\n"
    f"#define FONT_INTER_CELL_W {cell_w}u\n"
    f"#define FONT_INTER_CELL_H {cell_h}u\n"
    "static const uint16_t font_inter_offsets[39] = {"
    + ",".join(map(str, offsets)) + "};\n"
    "static const char font_inter_rle_b64[] =\n"
    + '"' + encoded + '";\n'
    "#endif\n"
)
output_path.parent.mkdir(parents=True, exist_ok=True)
output_path.write_text(header, encoding="utf-8")
print(f"Validated {len(glyphs)} glyphs, {len(rle)} RLE bytes, "
      f"{len(encoded)} base64 characters.")
