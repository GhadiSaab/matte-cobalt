#!/usr/bin/env python3
"""Cobalt's art, drawn the way Matte draws its own apps' (tvos
tools/app-art.py): the app's colour as a subtle gradient (a little lighter
at the top, a little darker at the bottom) and a white line glyph on the
24-unit grid, stroked 2 units wide with round ends.

The glyph is a play button in a circle: a player, without the triangle in
a rounded rectangle (YouTube's mark).

    tools/art.py        # needs rsvg-convert or resvg

Writes assets/banner.svg/png (1280x720: the tile on Home and in the Store)
and assets/icon.svg/png (512x512: Settings and notifications), both packed
into the OCI artifact by tools/oci.sh and tools/multi.sh.
"""
import sys

if sys.argv[1:2] in (["-h"], ["--help"]):
    print(__doc__.strip())
    sys.exit(0)

import colorsys
import json
import os
import shutil
import subprocess

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "assets")

# A circle, and a play triangle centred in it by its centroid.
GLYPH = "M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0M10 8.5l6 3.5l-6 3.5z"

# The colour the Store and the fallback tile use (manifest.json).
COLOUR = json.load(open(os.path.join(ROOT, "manifest.json")))["color"]


def shade(hex_colour, dl):
    """The same colour, its lightness moved by `dl` (HSL, 0..1)."""
    r, g, b = (int(hex_colour[i : i + 2], 16) / 255 for i in (1, 3, 5))
    h, l, s = colorsys.rgb_to_hls(r, g, b)
    r, g, b = colorsys.hls_to_rgb(h, min(max(l + dl, 0), 1), s)
    return "#%02X%02X%02X" % tuple(round(v * 255) for v in (r, g, b))


def svg(w, h, glyph_px):
    s = glyph_px / 24
    x, y = (w - glyph_px) / 2, (h - glyph_px) / 2
    return f"""<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">
  <defs>
    <linearGradient id="g" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="{shade(COLOUR, 0.06)}"/>
      <stop offset="1" stop-color="{shade(COLOUR, -0.04)}"/>
    </linearGradient>
  </defs>
  <rect width="{w}" height="{h}" fill="url(#g)"/>
  <g transform="translate({x} {y}) scale({s})" fill="none" stroke="#FFFFFF"
     stroke-width="2" stroke-linecap="round" stroke-linejoin="round">
    <path d="{GLYPH}"/>
  </g>
</svg>
"""


def render(src, png, w, h):
    if shutil.which("rsvg-convert"):
        cmd = ["rsvg-convert", "-w", str(w), "-h", str(h), "-o", png, src]
    elif shutil.which("resvg"):
        cmd = ["resvg", "-w", str(w), "-h", str(h), src, png]
    else:
        sys.exit("art.py: needs rsvg-convert or resvg")
    subprocess.run(cmd, check=True)


os.makedirs(OUT, exist_ok=True)
for name, (w, h, g) in {
    # The glyph as on Matte's tiles: 44 px on a 117 px tile.
    "banner": (1280, 720, 720 * 44 / 117),
    "icon": (512, 512, 300),
}.items():
    src = os.path.join(OUT, f"{name}.svg")
    with open(src, "w") as f:
        f.write(svg(w, h, g))
    png = os.path.join(OUT, f"{name}.png")
    render(src, png, w, h)
    print(os.path.relpath(png, ROOT))
