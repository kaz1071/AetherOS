#!/usr/bin/env python3
"""Convert wallpaper.png into a bounded RGB565 C array for the freestanding kernel."""
from pathlib import Path
import sys

source = Path(sys.argv[1] if len(sys.argv) > 1 else "wallpaper.png")
target = Path(sys.argv[2] if len(sys.argv) > 2 else "wallpaper_image.h")
MAX_W, MAX_H = 1280, 800

def empty_header():
    target.write_text(
        "#ifndef WALLPAPER_IMAGE_H\n#define WALLPAPER_IMAGE_H\n"
        "#define WALLPAPER_IMAGE_WIDTH 0u\n"
        "#define WALLPAPER_IMAGE_HEIGHT 0u\n"
        "static const unsigned short wallpaper_image[1] = { 0 };\n"
        "#endif\n",
        encoding="ascii",
    )

if not source.exists():
    empty_header()
    print("No wallpaper.png found; using the built-in AetherOS wallpaper.")
    raise SystemExit(0)

try:
    from PIL import Image
except ImportError:
    print("PNG wallpaper found, but Pillow is missing. Install it with: sudo pacman -S python-pillow", file=sys.stderr)
    raise SystemExit(1)

image = Image.open(source).convert("RGB")
image.thumbnail((MAX_W, MAX_H), Image.Resampling.LANCZOS)
width, height = image.size
pixels = list(image.getdata())

with target.open("w", encoding="ascii") as out:
    out.write("#ifndef WALLPAPER_IMAGE_H\n#define WALLPAPER_IMAGE_H\n")
    out.write(f"#define WALLPAPER_IMAGE_WIDTH {width}u\n")
    out.write(f"#define WALLPAPER_IMAGE_HEIGHT {height}u\n")
    out.write(f"static const unsigned short wallpaper_image[{width * height}] = {{\n")
    for row in range(height):
        values = []
        for red, green, blue in pixels[row * width:(row + 1) * width]:
            rgb565 = ((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3)
            values.append(f"0x{rgb565:04X}u")
        out.write("    " + ", ".join(values) + ("," if row + 1 < height else "") + "\n")
    out.write("};\n#endif\n")

print(f"Embedded {source}: {width}x{height} RGB565 ({width * height * 2:,} bytes).")
