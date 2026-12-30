#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the PlayStation and Xbox buttons for the game's text.

Buttons inside text are characters U+E31D.. of two small CFF fonts (or_font, or_font_eng). This script draws new outlines
for them and writes them as Type 2 charstrings to gfx-bridge/za_button_font.h; the bridge puts them into the font when
the game loads it (pokopia_button_font in live_texture_upload.c). The game's outlines are not copied: characters
without a PlayStation counterpart keep the ones in the player's font.

    python ps5/scripts/gen-za-font.py <or_font.otf> <or_font_eng.otf> [--preview out.png]

The fonts (unscrambled, from arc/ in the RomFS) are read for their size, for the place of their character table and to
check that everything fits. Needs fontTools and shapely.
"""
import argparse
import io
import math
import struct
from pathlib import Path

from fontTools.cffLib.specializer import commandsToProgram, programToCommands, specializeCommands
from fontTools.misc.psCharStrings import T2CharString
from fontTools.pens.basePen import NullPen
from fontTools.pens.t2CharStringPen import T2CharStringPen
from fontTools.ttLib import TTFont
from shapely.geometry import Polygon, box
from shapely.ops import unary_union

OUT = Path(__file__).resolve().parents[2] / "gfx-bridge" / "za_button_font.h"
FIRST, COUNT = 0xe31d, 14  # A B X Y L R ZL ZR, four arrows, + -
KEEP = None
BUTTONS = [("circle", "B"), ("cross", "A"), ("triangle", "Y"), ("square", "X"), ("L1", "LB"), ("R1", "RB"),
           ("L2", "LT"), ("R2", "RT"), KEEP, KEEP, KEEP, KEEP, ("options", "options"), ("touchpad", "view")]
CX, CY = 514, 402  # the round buttons' centre; their disc is the fonts' subroutine 0, drawn from the top
DISC = [CX, 880, "rmoveto", -107, "callsubr"]
K, W = 245, 94    # half the size of a symbol, and its line width
CAP = 480         # height of the letters below


def lines(*points):
    return [("M", points[0])] + [("L", p) for p in points[1:]]


def path(text):
    """SVG-like: M x y, L x y, C x y x y x y."""
    out, words = [], text.split()
    while words:
        op = words.pop(0)
        n = 6 if op == "C" else 2
        out.append((op, tuple(float(w) for w in words[:n])))
        del words[:n]
    return out


# letter: width, outline, counters
LETTERS = {
    "L": (275, lines((0, 0), (275, 0), (275, 98), (108, 98), (108, 480), (0, 480)), []),
    "T": (320, lines((106, 0), (214, 0), (214, 382), (320, 382), (320, 480), (0, 480), (0, 382), (106, 382)), []),
    "1": (195, lines((87, 0), (195, 0), (195, 480), (105, 480), (0, 405), (0, 295), (87, 350)), []),
    "2": (300, path("M 0 0 L 300 0 L 300 98 L 150 98 C 230 180 295 245 295 335 C 295 425 235 480 150 480 "
                    "C 70 480 12 430 5 350 L 108 338 C 112 370 125 390 148 390 C 172 390 188 370 188 335 "
                    "C 188 270 110 200 0 85"), []),
    "R": (325, path("M 0 0 L 0 480 L 165 480 C 255 480 310 430 310 340 C 310 270 275 225 220 205 L 325 0 L 205 0 "
                    "L 120 185 L 108 185 L 108 0"),
          [path("M 108 275 L 108 390 L 160 390 C 190 390 205 370 205 333 C 205 295 190 275 160 275")]),
    "B": (320, path("M 0 0 L 0 480 L 170 480 C 250 480 300 435 300 360 C 300 310 280 275 245 255 C 295 235 320 195 320 140 "
                    "C 320 50 260 0 170 0"),
          [path("M 105 290 L 105 392 L 160 392 C 185 392 197 372 197 342 C 197 310 185 290 160 290"),
           path("M 105 90 L 105 205 L 165 205 C 195 205 212 182 212 148 C 212 112 195 90 165 90")]),
    "A": (420, lines((0, 0), (150, 480), (270, 480), (420, 0), (305, 0), (275, 105), (145, 105), (115, 0)),
          [lines((172, 195), (248, 195), (210, 330))]),
    "X": (390, lines((0, 0), (130, 240), (10, 480), (135, 480), (195, 345), (255, 480), (380, 480), (260, 240), (390, 0),
                     (265, 0), (195, 145), (125, 0)), []),
    "Y": (380, lines((136, 0), (136, 190), (0, 480), (122, 480), (190, 310), (258, 480), (380, 480), (244, 190),
                     (244, 0)), []),
}


def circle(cx, cy, r):
    k = r * 0.5523
    return [("M", (cx, cy + r)), ("C", (cx - k, cy + r, cx - r, cy + k, cx - r, cy)),
            ("C", (cx - r, cy - k, cx - k, cy - r, cx, cy - r)), ("C", (cx + k, cy - r, cx + r, cy - k, cx + r, cy)),
            ("C", (cx + r, cy + k, cx + k, cy + r, cx, cy + r))]


def area(contour):
    """Twice the signed area over the end points; enough for the direction."""
    p = [c[1][-2:] for c in contour]
    return sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(p, p[1:] + p[:1]))


def turned(contour, anticlockwise):
    if (area(contour) > 0) == anticlockwise:
        return contour
    ends = [c[1][-2:] for c in contour]
    out = [("M", ends[-1])]
    for i in range(len(contour) - 1, 0, -1):
        op, v = contour[i]
        out.append(("L", ends[i - 1]) if op == "L" else ("C", (*v[2:4], *v[0:2], *ends[i - 1])))
    return out


def moved(contour, dx, dy, scale=1.0):
    return [(op, tuple(v * scale + (dy if i % 2 else dx) for i, v in enumerate(p))) for op, p in contour]


def polygons(shape):
    """Contours of a shapely shape cut out of a button: outside clockwise, holes anticlockwise."""
    out = []
    for part in getattr(shape, "geoms", [shape]):
        out.append(turned(lines(*part.exterior.coords[:-1]), False))
        out += [turned(lines(*ring.coords[:-1]), True) for ring in part.interiors]
    return out


def ring(points, width):
    shape = Polygon(points)
    return shape.buffer(width / 2, join_style="mitre").difference(shape.buffer(-width / 2, join_style="mitre"))


def letters(text, cx, cy, scale, gap=58):
    out, x = [], cx - (sum(LETTERS[c][0] for c in text) + gap * (len(text) - 1)) * scale / 2
    for c in text:
        width, outside, counters = LETTERS[c]
        out.append(turned(moved(outside, x, cy - CAP * scale / 2, scale), False))
        out += [turned(moved(counter, x, cy - CAP * scale / 2, scale), True) for counter in counters]
        x += (width + gap) * scale
    return out


def body(symbol):
    """A shoulder button or trigger, its outer upper corner cut round."""
    trigger = symbol[1] in "2T"
    x0, x1, y0, y1 = 36, 992, (-36 if trigger else -16), (856 if trigger else 812)
    big, r = (430 if trigger else 380), 64
    k = 0.4477
    shape = [("M", (x0 + big, y1)), ("C", (x0 + big * k, y1, x0, y1 - big * k, x0, y1 - big)), ("L", (x0, y0 + r)),
             ("C", (x0, y0 + r * k, x0 + r * k, y0, x0 + r, y0)), ("L", (x1 - r, y0)),
             ("C", (x1 - r * k, y0, x1, y0 + r * k, x1, y0 + r)), ("L", (x1, y1 - r)),
             ("C", (x1, y1 - r * k, x1 - r * k, y1, x1 - r, y1))]
    if symbol[0] == "R":
        shape = [(op, tuple(1028 - v if i % 2 == 0 else v for i, v in enumerate(p))) for op, p in shape]
    return turned(shape, True), (y0 + y1) / 2 - 24


def draw(symbol):
    """(uses the round disc, contours)"""
    if symbol == "circle":
        r = K * 1.12 + 6
        return True, [turned(circle(CX, CY, r), False), turned(circle(CX, CY, r - W), True)]
    if symbol == "cross":
        a, b = K * .92 * math.sqrt(2) + W / 3, W / 2
        bars = unary_union([box(-a, -b, a, b), box(-b, -a, b, a)])
        s = math.sqrt(.5)
        return True, polygons(Polygon([(CX + (x - y) * s, CY + (x + y) * s) for x, y in bars.exterior.coords]))
    if symbol == "triangle":
        return True, polygons(ring([(CX, CY + K * .98), (CX + K * 1.06, CY - K * .8), (CX - K * 1.06, CY - K * .8)], W))
    if symbol == "square":
        s = K * .86
        return True, polygons(ring([(CX - s, CY - s), (CX + s, CY - s), (CX + s, CY + s), (CX - s, CY + s)], W))
    if symbol == "options":
        return True, [c for dy in (-160, 0, 160) for c in polygons(box(CX - 255, CY + dy - 40, CX + 255, CY + dy + 40))]
    if symbol == "touchpad":
        return True, polygons(ring([(CX - 310, CY + 160), (CX + 310, CY + 160), (CX + 235, CY - 160), (CX - 235, CY - 160)], 72))
    if symbol == "view":
        front = box(CX - 85, CY - 215, CX + 255, CY + 45)
        back = box(CX - 255, CY - 45, CX + 85, CY + 215)
        cut = back.difference(back.buffer(-72, join_style="mitre")).difference(front.buffer(48, join_style="mitre"))
        return True, polygons(cut) + polygons(front.difference(front.buffer(-72, join_style="mitre")))
    if len(symbol) == 1:
        return True, letters(symbol, CX, CY, 1)
    shape, middle = body(symbol)
    return False, [shape] + letters(symbol, CX + (18 if symbol[0] == "L" else -18), middle, 1.08)


def charstring(symbol):
    disc, contours = draw(symbol)
    pen = T2CharStringPen(None, None)
    for contour in contours:
        points = [(op, [round(v) for v in p]) for op, p in contour]
        pen.moveTo(tuple(points[0][1]))
        for op, p in points[1:]:
            if op == "L":
                pen.lineTo(tuple(p))
            else:
                pen.curveTo(tuple(p[0:2]), tuple(p[2:4]), tuple(p[4:6]))
        pen.closePath()
    commands = programToCommands(pen.getCharString(optimize=False).program)
    if disc:  # the first move starts from the end of the disc, its top
        op, args = commands[0]
        assert op == "rmoveto"
        commands[0] = (op, [args[0] - CX, args[1] - 880])
    program = commandsToProgram(specializeCommands(commands, generalizeFirst=True, maxstack=48))
    code = T2CharString(program=(DISC if disc else []) + program)
    code.compile()
    return code.bytecode


def index(data):
    """(position of the CharStrings INDEX, glyph number of FIRST) in a font file."""
    font = TTFont(io.BytesIO(data))
    glyph = font.getGlyphID(font.getBestCmap()[FIRST])
    assert [font.getGlyphID(font.getBestCmap()[FIRST + i]) for i in range(COUNT)] == list(range(glyph, glyph + COUNT))
    glyphs, strings = font["maxp"].numGlyphs, font["CFF "].cff.topDictIndex[0].CharStrings
    first = strings[font.getGlyphOrder()[glyph]].bytecode
    for at in range(len(data) - 3):
        if struct.unpack_from(">H", data, at)[0] == glyphs and data[at + 2] == 2:
            start = at + 3 + 2 * (glyphs + 1) - 1 + struct.unpack_from(">H", data, at + 3 + 2 * glyph)[0]
            if data[start:start + len(first)] == first:
                return at, glyph
    raise SystemExit("character table not found")


def widths(data, glyph):
    """The width bytes in front of the outlines: 0 where the character has the font's default width.

    A Type 2 charstring starts with the difference to the font's nominal width, one byte (value + 139) from -107 to 107.
    The new outlines have to repeat it: the game breaks lines with this width."""
    font = TTFont(io.BytesIO(data))
    private, out = font["CFF "].cff.topDictIndex[0].Private, []
    for name in font.getGlyphOrder()[glyph:glyph + COUNT]:
        width = font["hmtx"][name][0]
        out.append(0 if width == private.defaultWidthX else width - private.nominalWidthX + 139)
        assert 0 <= out[-1] <= 246 and out[-1] != 1
    return out


def check_widths(data, glyph):
    """The widths in the outlines are the ones of the font's table. (Not the last one: the rest of the old outlines
    follows it, and fontTools reads on after its end.)"""
    font = TTFont(io.BytesIO(data))
    strings = font["CFF "].cff.topDictIndex[0].CharStrings
    for name in font.getGlyphOrder()[glyph:glyph + COUNT - 1]:
        strings[name].draw(NullPen())
        assert strings[name].width == font["hmtx"][name][0], (name, strings[name].width, font["hmtx"][name][0])


def patched(data, at, glyph, style, swap, code):
    """What pokopia_button_font does, for the check and the preview."""
    width = widths(bytes(data), glyph)
    data, glyphs = bytearray(data), struct.unpack_from(">H", data, at)[0]
    base = at + 3 + 2 * (glyphs + 1) - 1
    offsets = list(struct.unpack_from(f">{COUNT + 1}H", data, at + 3 + 2 * glyph))
    new = [bytes(data[base + offsets[i]:base + offsets[i + 1]]) if BUTTONS[i] is KEEP else code[BUTTONS[i][style]]
           for i in range(COUNT)]
    if swap:
        new[0], new[1] = new[1], new[0]
    new = [bytes([w]) + outline if w and button is not KEEP else outline for w, outline, button in zip(width, new, BUTTONS)]
    room, used = offsets[COUNT] - offsets[0], sum(map(len, new))
    if used > room:
        raise SystemExit(f"outlines do not fit: {used} of {room} bytes")
    data[base + offsets[0]:base + offsets[0] + used] = b"".join(new)
    for i in range(COUNT - 1):
        offsets[i + 1] = offsets[i] + len(new[i])
    struct.pack_into(f">{COUNT + 1}H", data, at + 3 + 2 * glyph, *offsets)
    return bytes(data), used, room


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("fonts", type=Path, nargs=2)
    parser.add_argument("--preview", type=Path)
    args = parser.parse_args()
    code = {symbol: charstring(symbol) for button in BUTTONS if button for symbol in button}
    fonts, sheets = [], []
    for source in args.fonts:
        data = source.read_bytes()
        at, glyph = index(data)
        fonts.append((len(data), at, glyph, widths(data, glyph)))
        for style in (0, 1):
            for swap in (False, True):
                new, used, room = patched(data, at, glyph, style, swap, code)
                print(f"{source.name} {('PlayStation', 'Xbox')[style]}: {used} of {room} bytes")
                assert widths(new, glyph) == widths(data, glyph)
                check_widths(new, glyph)
                sheets.append(new)
    text = ["/* GENERATED by ps5/scripts/gen-za-font.py - do not edit.",
            " * Button outlines drawn by that script, as Type 2 charstrings for the game's or_font and or_font_eng. */",
            "#ifndef POKOPIA_ZA_BUTTON_FONT_H", "#define POKOPIA_ZA_BUTTON_FONT_H", "", "#include <stdint.h>", ""]
    for symbol, data in code.items():
        text.append(f"static const uint8_t za_glyph_{symbol}[{len(data)}] = {{")
        text += ["    " + " ".join(f"{b:#04x}," for b in data[i:i + 16]) for i in range(0, len(data), 16)]
        text.append("};")
    text += ["", f"enum {{ ZA_BUTTON_GLYPHS = {COUNT} }}; /* from U+{FIRST:04X}; the first two are the right and the bottom button */",
             "typedef struct {", "    const uint8_t *data; /* NULL: the game's own */", "    uint16_t bytes;", "} ZaButtonGlyph;",
             "static const ZaButtonGlyph za_button_glyphs[2][ZA_BUTTON_GLYPHS] = { /* PlayStation, Xbox */"]
    for style in (0, 1):
        text.append("    {")
        text += ["        {0}," if b is KEEP else f"        {{za_glyph_{b[style]}, sizeof za_glyph_{b[style]}}}," for b in BUTTONS]
        text.append("    },")
    text += ["};", "/* The fonts: file size, position of the CharStrings INDEX (two-byte offsets), glyph of the first button, and the byte",
             " * that gives a button its width at the start of its outline (0: it has the font's default width). */",
             "static const struct { uint32_t size, index; uint16_t glyph; uint8_t width[ZA_BUTTON_GLYPHS]; } za_button_fonts[] = {"]
    text += [f"    {{{size}, {at}, {glyph}, {{{', '.join(map(str, width))}}}}}," for size, at, glyph, width in fonts] + ["};", "", "#endif", ""]
    OUT.write_text("\n".join(text), encoding="utf-8", newline="\n")
    if args.preview:
        from PIL import Image, ImageDraw, ImageFont
        image = Image.new("L", (COUNT * 110, len(sheets) * 170), 30)
        d = ImageDraw.Draw(image)
        for row, data in enumerate(sheets):
            for size, y in ((90, 5), (28, 120)):
                f = ImageFont.truetype(io.BytesIO(data), size)
                for i in range(COUNT):
                    d.text((i * 110 + 5, row * 170 + y), chr(FIRST + i), font=f, fill=255)
        image.save(args.preview)


if __name__ == "__main__":
    main()
