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

# GPS-lost icon height: the route pill's (FONT_TEXT capitals plus 12 px above
# and below, as PILL_H in display.cpp).
ICON_PX = CAP_PX + 2 * 12
ICON_PAD = 2        # blank border so no corner of the arrow is clipped
ICON_OUTLINE = True   # True: white pin, black outline and "?"; False: black pin, white "?"
ICON_STROKE = 6     # pin outline thickness (as the route pills' outline), when ICON_OUTLINE
ICON_Q_MARGIN = 6   # minimum white space between the outline and the "?"
ICON_Q_MAX = CAP_PX # "?" no taller than the minimum text size

CHARS = " 0123456789:-+./()ABCDEFGHIJKLMNOPQRSTUVWXYZ"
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


def _intersect(a1, a2, b1, b2):
    """Point where line a1-a2 meets line b1-b2."""
    (x1, y1), (x2, y2), (x3, y3), (x4, y4) = a1, a2, b1, b2
    den = (x1 - x2) * (y3 - y4) - (y1 - y2) * (x3 - x4)
    t = ((x1 - x3) * (y3 - y4) - (y1 - y3) * (x3 - x4)) / den
    return (x1 + t * (x2 - x1), y1 + t * (y2 - y1))


def _qmark(h_px):
    """A "?" whose ink is at most h_px tall: (font, bbox)."""
    lo, hi = 4, 1000
    while lo < hi:
        mid = (lo + hi + 1) // 2
        b = ImageFont.truetype(FONT_FILE, mid).getbbox("?", anchor="ls")
        lo, hi = (mid, hi) if b[3] - b[1] <= h_px else (lo, mid - 1)
    f = ImageFont.truetype(FONT_FILE, lo)
    return f, f.getbbox("?", anchor="ls")


def make_gps_lost_icon(h):
    """GPS-lost icon: a map pin (round head narrowing to a point), white inside
    with an ICON_STROKE black outline, and a black "?" in it, h px tall. Same
    style as the route pills. Like Material "not_listed_location".
    The "?" is centred left to right, as large as fits anywhere in the pin with
    ICON_Q_MARGIN of pin around it (at most ICON_Q_MAX), and placed in the middle of the heights
    where that size fits (so it can sit below the head's centre)."""
    import math
    from PIL import ImageChops, ImageFilter
    # Pin on a 24-unit grid: head circle centre (12, 9), radius 7; tip (12, 22).
    cx, cy, r, tip_y = 12.0, 9.0, 7.0, 22.0
    top_y = cy - r
    scale = (h - 2 * ICON_PAD) / (tip_y - top_y)
    w = int(math.ceil(2 * r * scale + 2 * ICON_PAD))

    def pin_pts(k, inset):
        """Pin polygon at k times the final size, shrunk evenly by inset units:
        the head radius shrinks by inset and the tip moves up so the sides stay
        parallel (inset * d / r along the axis)."""
        def to_px(x, y):
            return ((ICON_PAD + (x - (cx - r)) * scale) * k, (ICON_PAD + (y - top_y) * scale) * k)
        d = tip_y - cy
        ri, ti = r - inset, tip_y - inset * d / r
        half = math.degrees(math.acos(ri / (ti - cy)))    # tangent points from the tip
        a0, a1 = 90 + half, 90 - half + 360               # arc over the top of the head
        pts = [to_px(cx + ri * math.cos(math.radians(a)), cy + ri * math.sin(math.radians(a)))
               for a in [a0 + (a1 - a0) * i / 180 for i in range(181)]]
        pts.append(to_px(cx, ti))
        return pts, to_px(cx, cy)

    stroke = ICON_STROKE / scale if ICON_OUTLINE else 0    # outline thickness in grid units

    def pin(k):
        """Outlined pin (white inside, value 0) at k times the final size; ink = 255."""
        outer, head_c = pin_pts(k, 0)
        inner, _ = pin_pts(k, stroke)
        img = Image.new("L", (w * k, h * k), 0)
        dr = ImageDraw.Draw(img)
        dr.polygon(outer, fill=255)
        if ICON_OUTLINE:
            dr.polygon(inner, fill=0)
        return img, head_c, r * scale * k

    def inside(k):
        """The white inside of the pin, as a mask (255 = inside)."""
        inner, _ = pin_pts(k, stroke)
        img = Image.new("L", (w * k, h * k), 0)
        ImageDraw.Draw(img).polygon(inner, fill=255)
        return img

    _, (hx, hy), hr = pin(1)
    room = inside(1).point(lambda v: 255 if v >= 128 else 0).filter(ImageFilter.MinFilter(2 * ICON_Q_MARGIN + 1))
    q_px = q_cy = None
    for qh in range(min(h, ICON_Q_MAX), 10, -1):
        f, b = _qmark(qh)
        q = Image.new("L", (b[2] - b[0], b[3] - b[1]), 0)
        ImageDraw.Draw(q).text((-b[0], -b[1]), "?", font=f, fill=255, anchor="ls")
        q = q.point(lambda v: 255 if v >= 128 else 0)
        x = round(hx - q.size[0] / 2)
        ys = [y for y in range(0, h - q.size[1] + 1)
              if ImageChops.subtract(q, room.crop((x, y, x + q.size[0], y + q.size[1]))).getbbox() is None]
        if ys:
            q_px = b[3] - b[1]
            q_cy = (ys[0] + ys[-1]) / 2 + q.size[1] / 2   # middle of the heights where it fits
            break
    print(f"  GPS-lost icon: map pin {w} x {h} px, head {round(2 * hr)} px, '?' {q_px} px tall, "
          f"centre {q_cy - hy:+.1f} px from the head's centre")

    # Draw 8x larger and scale down for smooth edges
    k = 8
    img, (hxk, hyk), _ = pin(k)
    f, b = _qmark(q_px * k)
    ImageDraw.Draw(img).text((hxk - (b[0] + b[2]) / 2, q_cy * k - (b[1] + b[3]) / 2), "?", font=f, fill=255 if ICON_OUTLINE else 0, anchor="ls")
    small = img.resize((w, h), Image.LANCZOS)
    px = small.load()
    rows = [[1 if px[x, y] >= 128 else 0 for x in range(w)] for y in range(h)]
    out = [f"// ICON_GPS_LOST: outlined map pin with a question mark, {w} x {h} px, same format as a glyph",
           f"#define ICON_GPS_LOST_W {w}",
           f"#define ICON_GPS_LOST_H {h}",
           "static const uint8_t ICON_GPS_LOST_bits[] = {"]
    data = []
    for r in rows:
        for b in range(0, w, 8):
            byte = 0
            for j in range(8):
                if b + j < w and r[b + j]:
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

    with open(OUT_FILE, "w") as f:
        f.write("\n".join(out))
    print(f"wrote {os.path.normpath(OUT_FILE)} ({n1 + n2} bytes of bitmaps)")


if __name__ == "__main__":
    main()
