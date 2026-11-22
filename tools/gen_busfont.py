#!/usr/bin/env python3
"""Generates components/display/busfont.h: the display's bitmap font.

    python3 tools/gen_busfont.py

Needs Python 3 with Pillow (built with libraqm, for tabular digits).

Size: capital letters are CAP_IN inches tall on the panel. The pixel size comes
from a measurement on the real panel (MEASURED_CAP_*): a capital letter drawn
MEASURED_CAP_PX pixels tall measured MEASURED_CAP_CM. If the new letters do not
measure CAP_IN, correct the measurement here and run this again.

Bitmap format (read by drawText() in display.cpp): one bit per pixel, rows
padded to whole bytes, most significant bit first. yoff = rows from the top of
the bitmap down to the baseline, xoff = columns from the pen position.

The ADA checks (2010 ADA Standards 703.5, visual characters) are printed:
stroke width, character width and character spacing, all relative to the
height of the capital I.
"""

import math
import os
import sys

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT_FILE = os.path.join(HERE, "fonts", "InterDisplay-Bold.ttf")   # Inter Display: spaced for large sizes
OUT_FILE = os.path.join(HERE, "..", "components", "display", "busfont.h")

CAP_IN = 5 / 8                 # target capital height, inches
MEASURED_CAP_PX = 65           # measurement on the panel: this many pixels ...
MEASURED_CAP_CM = 1.58         # ... measured this tall (earlier: 46 px = 1.1 cm, consistent)
# Rounded up: CAP_IN is the ADA minimum, so never come out under it.
CAP_PX = math.ceil(MEASURED_CAP_PX * (CAP_IN * 2.54) / MEASURED_CAP_CM)

# FONT_BIG: the route and the ETA number. A style choice, larger than the minimum.
BIG_CAP_PX = 90

# GPS-lost icon size (square): between the minimum text and FONT_BIG.
ICON_PX = 80

CHARS = " 0123456789:-+./ABCDEFGHIJKLMNOPQRSTUVWXYZ"
FEATURES = ["tnum"]            # tabular digits: numbers keep their width as they change

ADA_MIN_SPACING = 0.10         # gap between characters, fraction of the I height (10..35 %)
ADA_MAX_SPACING = 0.35


def ink_bbox(font, ch):
    """Ink bounding box relative to the pen at the baseline: (x0, top, x1, bottom), top < 0."""
    return font.getbbox(ch, anchor="ls", features=FEATURES)


def font_for_cap(cap_px):
    """Largest font size whose capital H is cap_px tall."""
    lo, hi = 4, 1000
    while lo < hi:
        mid = (lo + hi + 1) // 2
        f = ImageFont.truetype(FONT_FILE, mid)
        x0, top, x1, bottom = ink_bbox(f, "H")
        if bottom - top <= cap_px:
            lo = mid
        else:
            hi = mid - 1
    return lo, ImageFont.truetype(FONT_FILE, lo)


def render(font, ch):
    """(bitmap rows as lists of 0/1, w, h, xoff, yoff, advance before spacing is adjusted)."""
    advance = round(font.getlength(ch, features=FEATURES))
    if ch == " ":
        return [], 0, 0, 0, 0, advance
    x0, top, x1, bottom = ink_bbox(font, ch)
    w, h = x1 - x0, bottom - top
    img = Image.new("L", (w, h), 0)
    ImageDraw.Draw(img).text((-x0, -top), ch, font=font, fill=255, anchor="ls", features=FEATURES)
    px = img.load()
    rows = [[1 if px[x, y] >= 128 else 0 for x in range(w)] for y in range(h)]
    return rows, w, h, x0, -top, advance


def side_bearings(g):
    """Blank columns between the ink and the pen start / advance (left, right)."""
    rows, w, h, xoff, yoff, adv = g
    cols = [x for x in range(w) if any(r[x] for r in rows)]
    if not cols:
        return None
    return xoff + cols[0], adv - (xoff + cols[-1] + 1)


def make_font(name, cap_px, note):
    """C source lines for one font, plus its ADA report."""
    size, font = font_for_cap(cap_px)
    glyphs = {c: render(font, c) for c in CHARS}

    # Spacing: every character gets at least half the ADA minimum gap on each
    # side, so any pair is at least the minimum apart. Only characters that are
    # tighter than that are widened; the rest keep the font's own spacing.
    half = math.ceil(ADA_MIN_SPACING * cap_px / 2)
    bearings, pad = {}, {}
    for c, g in glyphs.items():
        if c == " ":
            continue
        lsb, rsb = side_bearings(g)
        pad[c] = (max(0, half - lsb), max(0, half - rsb))
        bearings[c] = (lsb + pad[c][0], rsb + pad[c][1])
    widened = sum(1 for p in pad.values() if p != (0, 0))

    # ADA proportions, measured on the bitmaps
    stroke = max(sum(r) for r in glyphs["I"][0])
    o_w = glyphs["O"][1]
    letters = [c for c in CHARS if c.isalpha()]
    # Letters and digits. Punctuation pairs (e.g. "--") can exceed 35 % because the
    # hyphen is narrow; they never appear on the board.
    chars = [c for c in CHARS if c.isalnum()]
    gaps = [bearings[a][1] + bearings[b][0] for a in chars for b in chars]
    inches = cap_px * MEASURED_CAP_CM / MEASURED_CAP_PX / 2.54
    print(f"{name}: capital height {cap_px} px ({inches:.3f} in), Inter Display Bold size {size}, "
          f"{widened} characters widened to a {half} px minimum side bearing")
    print(f"  ADA stroke width  {stroke / cap_px:5.1%} of I height (10..30 %)")
    print(f"  ADA char width    {o_w / cap_px:5.1%} (O width / I height, 55..110 %)")
    print(f"  ADA char spacing  {min(gaps) / cap_px:5.1%} .. {max(gaps) / cap_px:5.1%} (10..35 %), letter and digit pairs")

    out = [
        f"// {name}: {note}. Inter Display Bold, cap height {cap_px} px ({inches:.3f} in), font size {size}, "
        f"tabular digits, side bearings at least {half} px",
        f"#define {name}_CAP {cap_px}",
        f"static const uint8_t {name}_bits[] = {{",
    ]
    data, table, offset = [], [], 0
    for c in CHARS:
        rows, w, h, xoff, yoff, adv = glyphs[c]
        if c in pad:
            xoff += pad[c][0]
            adv += pad[c][0] + pad[c][1]
        for r in rows:
            for b in range(0, w, 8):
                byte = 0
                for k in range(8):
                    if b + k < w and r[b + k]:
                        byte |= 0x80 >> k
                data.append(byte)
        table.append(f"    {{'{c}', {offset}, {w}, {h}, {xoff}, {yoff}, {adv}}},")
        offset += ((w + 7) // 8) * h
    for i in range(0, len(data), 24):
        out.append("    " + ",".join(f"0x{v:02X}" for v in data[i:i + 24]) + ",")
    out.append("};")
    out.append(f"static const BusGlyph {name}_glyphs[] = {{")
    out.extend(table)
    out.append("};")
    out.append(f"static const BusFont {name} = {{ {name}_bits, {name}_glyphs, {len(CHARS)}, {cap_px} }};")
    out.append("")
    return out, len(data)


def make_gps_lost_icon(h):
    """GPS-lost icon: a solid navigation arrow (pointing up-right) with a "?" cut
    out of it, h px square. Drawn 8x larger and scaled down for smooth edges."""
    k = 8
    big = h * k
    # Navigation arrow on a 24-unit grid (same shape as Material "near_me"), tip top-right.
    pts = [(21, 3), (3, 10.53), (3, 11.51), (9.84, 14.16), (12.48, 21), (13.46, 21)]
    x0, y0, span = 3, 3, 18
    img = Image.new("L", (big, big), 0)
    d = ImageDraw.Draw(img)
    d.polygon([((x - x0) * big / span, (y - y0) * big / span) for x, y in pts], fill=255)
    # "?" in the widest part of the arrow
    q_h = big * 0.42
    size, font = font_for_cap(round(q_h))
    cx, cy = (13.1 - x0) * big / span, (11.5 - y0) * big / span
    qx0, qtop, qx1, qbottom = font.getbbox("?", anchor="ls")
    d.text((cx - (qx0 + qx1) / 2, cy - (qtop + qbottom) / 2), "?", font=font, fill=0, anchor="ls")
    small = img.resize((h, h), Image.LANCZOS)
    px = small.load()
    rows = [[1 if px[x, y] >= 128 else 0 for x in range(h)] for y in range(h)]
    out = [f"// ICON_GPS_LOST: navigation arrow with a question mark, {h} x {h} px, same format as a glyph",
           f"#define ICON_GPS_LOST_W {h}",
           f"#define ICON_GPS_LOST_H {h}",
           "static const uint8_t ICON_GPS_LOST_bits[] = {"]
    data = []
    for r in rows:
        for b in range(0, h, 8):
            byte = 0
            for j in range(8):
                if b + j < h and r[b + j]:
                    byte |= 0x80 >> j
            data.append(byte)
    for i in range(0, len(data), 24):
        out.append("    " + ",".join(f"0x{v:02X}" for v in data[i:i + 24]) + ",")
    out.append("};")
    out.append("")
    return out, rows


def main():
    if not os.path.exists(FONT_FILE):
        sys.exit("font not found: " + FONT_FILE)
    if BIG_CAP_PX < CAP_PX:
        sys.exit("BIG_CAP_PX is below the ADA minimum CAP_PX")
    out = [
        "// busfont.h - generated by tools/gen_busfont.py (do not edit by hand)",
        "// Font: Inter Display Bold (rsms.me/inter), SIL Open Font License 1.1, see tools/fonts/Inter-LICENSE.txt",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "struct BusGlyph { char c; uint32_t offset; uint8_t w, h; int8_t xoff; uint8_t yoff; uint8_t advance; };",
        "struct BusFont { const uint8_t * bits; const BusGlyph * glyphs; uint8_t count; uint8_t cap; };",
        "",
    ]
    text, n1 = make_font("FONT_TEXT", CAP_PX, f"all text at the ADA minimum ({CAP_IN:.3f} in capitals)")
    big, n2 = make_font("FONT_BIG", BIG_CAP_PX, "route and ETA number")
    out += text + big
    icon, rows = make_gps_lost_icon(ICON_PX)
    out += icon
    print(f"ICON_GPS_LOST: {ICON_PX} x {ICON_PX} px")
    with open(OUT_FILE, "w") as f:
        f.write("\n".join(out))
    print(f"wrote {os.path.normpath(OUT_FILE)} ({n1 + n2} bytes of bitmaps)")


if __name__ == "__main__":
    main()
