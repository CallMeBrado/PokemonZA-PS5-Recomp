#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the PlayStation and Xbox button icons for the game's UI.

The game draws its button prompts from small BC5 textures, one per button (icon_key_a_00, ...), copied into every
layout that needs them. Their second channel is the button's shape, their first the symbol on it, dark on white. This
script draws new symbols and writes them as BC4 blocks to gfx-bridge/za_button_icons.h; the bridge puts them into the
first channel when it uploads such a texture (live_texture_upload.c), recognising it by a hash of its blocks. The
camera's own icons (photomode_icon_..) hold a picture with a small button on it; one of them is in colour (BC3), and
gets colour blocks. Only the middle of the button is replaced there. PANELS lists the pictures with a button painted in
elsewhere: two labels of the main menu, and the controller in the options (BC4), whose buttons are drawn anew.

Everything in the header is drawn here. The game's textures are read for that hash and for the symbols' places only.

    python ps5/scripts/gen-za-icons.py --romfs <romfs dir> --oodle <oo2core_9_win64.dll> [--preview out.png]

Buttons by position (horizon/hid_ps4.c): A right, B bottom, X top, Y left, L/R=L1/R1, ZL/ZR=L2/R2, + OPTIONS,
- touch pad.
"""
import argparse
import ctypes
import re
import runpy
import struct
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageOps

HERE = Path(__file__).resolve().parent
OUT = HERE.parent.parent / "gfx-bridge" / "za_button_icons.h"
dump = runpy.run_path(str(HERE.parent / "tools" / "za-shader-dump.py"))
SS = 8  # supersampling
INK = 0
GREY = 102  # of the buttons on the options' controller

# These packs hold every icon.
PACKS = ["arc/uidataphotomodeview_photomode_top_00.truiv.trpak", "arc/uidataoptionview_option_controlsetting_00.truiv.trpak",
         "arc/uidatawaza_rememberwaza_remember_00_tch.arc.trpak", "arc/uidatatitle_menuview_title_menu_00.truiv.trpak",
         "arc/uidatadonut_shopview_donut_shop_result_00.truiv.trpak",
         "arc/uidatamain_menuview_main_menu_report_00.truiv.trpak"] + \
        [f"arc/uidatatitle_menutitle_menu_00_{language}.arc.trpak" for language in ("spa", "ltm", "ita", "ger", "fre", "eng")]

# texture: symbols, left to right, as (PlayStation, Xbox)
A, B, X, Y = ("circle", "B"), ("cross", "A"), ("triangle", "Y"), ("square", "X")
L, R, ZL, ZR = ("L1", "LB"), ("R1", "RB"), ("L2", "LT"), ("R2", "RT")
OPTIONS, PAD = ("options", "options"), ("touchpad", "view")
ICONS = {
    "icon_key_a_00": [A], "icon_key_b_00": [B], "icon_key_x_00": [X], "icon_key_y_00": [Y], "icon_key_y_hold_00": [Y],
    "icon_key_l_00": [L], "icon_key_r_00": [R], "icon_key_zl_00": [ZL], "icon_key_zr_00": [ZR],
    "icon_key_l_ol_00": [L], "icon_key_r_ol_00": [R], "icon_key_zl_keep_00": [ZL], "icon_key_zr_keep_00": [ZR],
    "icon_key_lr_00": [L, R], "icon_key_zlzr_00": [ZL, ZR],
    "icon_key_plus_00": [OPTIONS], "icon_key_plus_01": [OPTIONS], "icon_key_minus_00": [PAD],
    "icon_key_stick_l_push_00": [("L3", "LS")], "icon_key_stick_r_push_00": [("R3", "RS")],
    "grptext_title_key_guide_00": [A],
    "photomode_icon_00": [X], "photomode_icon_02": [OPTIONS], "photomode_icon_03": [Y], "photomode_icon_05": [A],
}
# picture: areas to replace, as (x, y, width, height, what to draw), all in blocks of 4 pixels; painted by panel().
PANELS = {
    "main_menu_guide_icon_00": [(20, 4, 32, 32, ("key", 23, 8.2, 51, 34, ZR))],
    "main_menu_guide_icon_01": [(28, 4, 32, 28, ("key", 31.2, 5.6, 56.2, 30.4, OPTIONS))],
    "option_controlsetting_controller_00": [
        (288, 48, 80, 72, ("face",)), (180, 104, 76, 80, ("blank",)),
        (128, 28, 24, 16, ("mark", 140, 36.5, 9, PAD)), (284, 24, 28, 24, ("mark", 297.5, 36.5, 11, OPTIONS))],
    "option_controlsetting_controller_01": [
        (96, 68, 28, 16, ("label", 109.5, 77, ZL)), (316, 68, 24, 16, ("label", 328.5, 77, ZR)),
        (100, 100, 20, 16, ("label", 109.5, 108.4, L)), (316, 100, 24, 16, ("label", 328.5, 108.4, R))],
}
CONFIRM = ("icon_key_a_", "icon_key_b_", "grptext", "photomode_icon_05")
SWAP = {"circle": "cross", "cross": "circle", "A": "B", "B": "A"}  # with Cross (Xbox: A) confirming


BC5, BC3, BC4 = 0, 1, 2  # ZaButtonIcon.format
FORMATS = {0x1e: BC5, 0x1c: BC3, 0x1d: BC4}


# ------------------------------------------------------------------ reading the game's textures
def name_hash(name):
    value = 0xcbf29ce484222645
    for c in name.encode():
        value = ((value ^ c) * 0x100000001b3) & (2 ** 64 - 1)
    return value


def pack_offsets(archive):
    """{name hash: (offset, size)} of data.trpfs."""
    with open(archive, "rb") as f:
        f.seek(8)
        end = struct.unpack("<Q", f.read(8))[0]
        f.seek(end)
        index = f.read()
    fields = dump["table"](index, struct.unpack_from("<I", index)[0])
    names, starts = (dump["vector"](index, fields[i]) for i in (0, 1))
    names, starts = (struct.unpack_from(f"<{count}Q", index, at) for count, at in (names, starts))
    order = sorted(starts) + [end]
    following = dict(zip(order, order[1:]))
    return {name: (start, following[start] - start) for name, start in zip(names, starts)}


def files(pack, oodle):
    for compression, size, stored in dump["pack_files"](pack):
        if compression == 255:
            yield bytes(stored)
            continue
        out = ctypes.create_string_buffer(size)
        if oodle(bytes(stored), len(stored), out, size, 1, 0, 0, None, 0, None, None, None, 0, 3) != size:
            raise SystemExit("Oodle could not decompress a file")
        yield out.raw[:size]


def textures(data):
    """(name, width, height, block height log2, format, blocks) of the BC5, BC3 and BC4 textures of every BNTX in data."""
    at = data.find(b"BNTX\0\0\0\0")
    while at >= 0:
        def u(fmt, offset):
            return struct.unpack_from("<" + fmt, data, at + offset)[0]
        for i in range(u("I", 0x24)):
            t = u("Q", u("Q", 0x28) + 8 * i)
            if data[at + t:at + t + 4] != b"BRTI" or u("I", t + 0x1c) >> 8 not in FORMATS:
                continue
            name = u("Q", t + 0x60)
            text = data[at + name + 2:at + name + 2 + u("H", name)].decode("latin1")
            pixels = at + u("Q", u("Q", t + 0x70))
            yield (text.split("^")[0], u("I", t + 0x24), u("I", t + 0x28), u("I", t + 0x34),
                   FORMATS[u("I", t + 0x1c) >> 8], data[pixels:pixels + u("I", t + 0x50)])
        at = data.find(b"BNTX\0\0\0\0", at + 8)


def untile(data, width, height, log2, block=16):
    """Block-linear texture to rows of blocks."""
    columns, rows, gobs = (width + 3) // 4, (height + 3) // 4, 8 << log2
    pitch = (columns * block + 63) // 64
    out = bytearray()
    for y in range(rows):
        for x in range(columns):
            b, line = x * block, y % 8
            o = y // gobs * pitch * gobs * 64 + b // 64 * gobs * 64 + y % gobs // 8 * 512
            o += ((b % 64 & 32) << 3 | (line & 6) << 5 | (b % 64 & 16) << 1 | (line & 1) << 4) + b % 16
            out += data[o:o + block]
    return bytes(out)


def bc4_decode(blocks, columns, rows, step, first):
    image = np.zeros((rows * 4, columns * 4), np.uint8)
    for i in range(columns * rows):
        b = blocks[i * step + first:i * step + first + 8]
        a, z = b[0], b[1]
        palette = [a, z] + ([((7 - k) * a + k * z) // 7 for k in range(1, 7)] if a > z else
                            [((5 - k) * a + k * z) // 5 for k in range(1, 5)] + [0, 255])
        bits = int.from_bytes(b[2:], "little")
        y, x = i // columns * 4, i % columns * 4
        image[y:y + 4, x:x + 4] = np.array([palette[bits >> 3 * k & 7] for k in range(16)]).reshape(4, 4)
    return image


def bc4_encode(image):
    out = bytearray()
    for y in range(0, image.shape[0], 4):
        for x in range(0, image.shape[1], 4):
            p = image[y:y + 4, x:x + 4].astype(int).ravel()
            a, z = int(p.max()), int(p.min())
            if a == z:
                out += bytes((a, z)) + bytes(6)
                continue
            palette = np.array([a, z] + [((7 - k) * a + k * z) // 7 for k in range(1, 7)])
            index = np.abs(p[:, None] - palette[None]).argmin(1)
            out += bytes((a, z)) + sum(int(v) << 3 * k for k, v in enumerate(index)).to_bytes(6, "little")
    return bytes(out)


def rgb565(c):
    return np.array([(c >> 11) * 255 // 31, (c >> 5 & 63) * 255 // 63, (c & 31) * 255 // 31])


def bc1_decode(blocks, columns, rows):
    """The colours of BC3 blocks."""
    image = np.zeros((rows * 4, columns * 4, 3), np.uint8)
    for i in range(columns * rows):
        first, second, bits = struct.unpack_from("<HHI", blocks, i * 16 + 8)
        a, z = rgb565(first), rgb565(second)
        palette = [a, z, (2 * a + z) // 3, (a + 2 * z) // 3]
        y, x = i // columns * 4, i % columns * 4
        image[y:y + 4, x:x + 4] = np.array([palette[bits >> 2 * k & 3] for k in range(16)]).reshape(4, 4, 3)
    return image


def bc1_encode(image, ink, paper):
    """Colour blocks of a grey image: 0 is ink, 255 paper."""
    pack = lambda c: int(c[0]) >> 3 << 11 | int(c[1]) >> 2 << 5 | int(c[2]) >> 3
    first, second = pack(paper), pack(ink)
    assert first > second
    out = bytearray()
    for y in range(0, image.shape[0], 4):
        for x in range(0, image.shape[1], 4):
            step = np.rint((255 - image[y:y + 4, x:x + 4].astype(int).ravel()) / 85).astype(int)
            out += struct.pack("<HHI", first, second, sum((0, 2, 3, 1)[v] << 2 * k for k, v in enumerate(step)))
    return bytes(out)


def fnv64(data):
    """FNV-1a over 64-bit words, as live_texture_upload.c computes it."""
    value = 0xcbf29ce484222325
    for word in struct.unpack(f"<{len(data) // 8}Q", data):
        value = ((value ^ word) * 0x100000001b3) & (2 ** 64 - 1)
    return value


# ------------------------------------------------------------------ drawing
def font(size):
    for path in ("C:/Windows/Fonts/arialbd.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                 "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"):
        if Path(path).exists():
            return ImageFont.truetype(path, size)
    raise SystemExit("no bold sans font found")


def outline(d, points, width):
    """A closed line with round corners."""
    for (xa, ya), (xb, yb) in zip(points, points[1:] + points[:1]):
        d.line((xa, ya, xb, yb), fill=INK, width=round(width))
        for x, y in ((xa, ya), (xb, yb)):
            d.ellipse((x - width / 2, y - width / 2, x + width / 2, y + width / 2), fill=INK)


def draw(d, symbol, cx, cy, height, wide):
    """symbol at (cx, cy); height is that of the letter it replaces, wide the room it has. Supersampled pixels."""
    k, w = height * 0.52, height * 0.2
    if symbol == "options":
        k, w = k * .9, w * .85
    if symbol == "circle":
        r = k * 1.12
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=INK, width=round(w))
    elif symbol == "cross":
        for s in (1, -1):
            outline(d, [(cx - k * .92, cy - s * k * .92), (cx + k * .92, cy + s * k * .92)], w)
    elif symbol == "triangle":
        outline(d, [(cx, cy - k * 1.2), (cx + k * 1.15, cy + k * .75), (cx - k * 1.15, cy + k * .75)], w)
    elif symbol == "square":
        outline(d, [(cx - k * .88, cy - k * .88), (cx + k * .88, cy - k * .88), (cx + k * .88, cy + k * .88),
                    (cx - k * .88, cy + k * .88)], w)
    elif symbol == "options":
        for dy in (-.72, 0, .72):
            d.rounded_rectangle((cx - k * 1.15, cy + dy * k - w / 2, cx + k * 1.15, cy + dy * k + w / 2), w / 2, fill=INK)
    elif symbol == "touchpad":  # wider at the top, like the DualSense's
        outline(d, [(cx - k * 1.35, cy - k * .68), (cx + k * 1.35, cy - k * .68), (cx + k * 1.02, cy + k * .68),
                    (cx - k * 1.02, cy + k * .68)], w * .8)
    elif symbol == "view":  # two windows, one behind the other
        d.rectangle((cx - k * 1.05, cy - k * .85, cx + k * .35, cy + k * .3), outline=INK, width=round(w * .8))
        d.rectangle((cx - k * .55, cy - k * .4, cx + k * 1.15, cy + k * .95), fill=255)
        d.rectangle((cx - k * .35, cy - k * .2, cx + k * 1.05, cy + k * .85), outline=INK, width=round(w * .8))
    else:
        f = font(round(height * 1.38))
        box = d.textbbox((0, 0), symbol, font=f)
        if box[2] - box[0] > wide:
            f = font(int(f.size * wide / (box[2] - box[0])))
            box = d.textbbox((0, 0), symbol, font=f)
        d.text((cx - (box[2] + box[0]) / 2, cy - (box[3] + box[1]) / 2), symbol, font=f, fill=INK)


def panel(what, area, style):
    """Grey pixels of an area of PANELS: what is painted there, with the symbols of style (0 PlayStation, 1 Xbox)."""
    x0, y0, w, h = area
    at = lambda *v: tuple((c - (x0, y0)[i % 2]) * SS for i, c in enumerate(v))
    kind, args = what[0], what[1:]

    def symbol(image, pair, cx, cy, height, room, ink):
        mask = Image.new("L", image.size, 255)
        draw(ImageDraw.Draw(mask), pair[style], *at(cx, cy), height * SS, room * SS)
        image.paste(ink, mask=ImageOps.invert(mask))

    image = Image.new("L", (w * SS, h * SS), {"key": 255, "label": GREY}.get(kind, 0))
    d = ImageDraw.Draw(image)
    if kind == "key":  # a dark button on a light label
        left, top, right, bottom, pair = args
        size = bottom - top
        if pair is OPTIONS:
            d.ellipse(at(left, top, right, bottom), fill=0)
        else:  # the trigger's shape: one corner rounder than the others
            d.rounded_rectangle(at(left, top, right, bottom), 4 * SS, fill=0)
            corner = 14
            d.rectangle(at(right - corner, top - 1, right + 1, top + corner), fill=255)
            d.pieslice(at(right - 2 * corner, top, right, top + 2 * corner), 270, 360, fill=0)
        symbol(image, pair, (left + right) / 2, (top + bottom) / 2 + (pair is not OPTIONS), size * .46, size * .8, 255)
    elif kind == "face":
        for pair, cx, cy in ((X, 327.6, 60.6), (B, 327.6, 105.6), (Y, 304.1, 83), (A, 351, 83)):
            d.ellipse(at(cx - 12, cy - 12, cx + 12, cy + 12), fill=255)
            d.ellipse(at(cx - 9.8, cy - 9.8, cx + 9.8, cy + 9.8), fill=GREY)
            symbol(image, pair, cx, cy + (pair is X and style == 0) * .4, 8.4, 13, 255)
    elif kind == "mark":
        cx, cy, height, pair = args
        symbol(image, pair, cx, cy, height, 20, 255)
    elif kind == "label":
        cx, cy, pair = args
        if y0 == 100:  # the shoulder button's edges
            d.rectangle(at(x0, 90, x0 + w, 102), fill=255)
            d.rectangle(at(x0, 114.9, x0 + w, 120), fill=255)
        symbol(image, pair, cx, cy, 8.2, 16, 255)
    return np.array(image.resize((w, h), Image.BOX))


def places(name, letter, shape, count):
    """(cx, cy, height, room) of each symbol: where the game's dark letter is on the button."""
    if name.startswith("grptext"):  # text, then the button: its disc is the last thing in the shape channel
        columns = np.nonzero((shape > 128).any(0))[0]
        gaps = np.nonzero(np.diff(columns) > 4)[0]
        runs = np.split(columns, gaps + 1)
        disc = max(runs, key=lambda run: (shape[:, run] > 128).mean() * (len(run) > 30))  # letters fill less
        rows = np.nonzero((shape[:, disc] > 128).any(1))[0]
        cx, cy, size = disc.mean() + .5, rows.mean() + .5, len(disc)
        return [(cx, cy, size * .42, size * .7)]
    if name.startswith("photomode"):  # the button is the blob in the lower right corner
        solid = shape > 128
        ys, xs = np.nonzero(solid)
        todo, disc = [max(zip(ys, xs), key=sum)], np.zeros_like(solid)
        while todo:
            y, x = todo.pop()
            if solid[y, x] and not disc[y, x]:
                disc[y, x] = True
                todo += [(v, w) for v, w in ((y - 1, x), (y + 1, x), (y, x - 1), (y, x + 1))
                         if 0 <= v < solid.shape[0] and 0 <= w < solid.shape[1]]
        ys, xs = np.nonzero(disc)
        cx, cy, radius = (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2, (xs.max() - xs.min() + 1) / 2
        yy, xx = np.mgrid[:shape.shape[0], :shape.shape[1]] + .5
        ys, xs = np.nonzero((np.hypot(xx - cx, yy - cy) < radius - 2.5) & (letter < 110))
        return [(cx, cy, max(ys.max() - ys.min(), xs.max() - xs.min()) + 1, radius * 1.5)]
    out, width = [], shape.shape[1] / count
    for i in range(count):
        a, b = round(i * width), round((i + 1) * width)
        inside = Image.fromarray(shape[:, a:b])
        solid = np.array(inside) > 250
        ys, xs = np.nonzero(solid & (letter[:, a:b] < 110))
        bx = np.nonzero(solid.any(0))[0]
        height = max(ys.max() - ys.min(), (xs.max() - xs.min()) * .9 if name.startswith("icon_key_minus") else 0) + 1
        out.append((a + (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2, height, len(bx) - 5))
    return out


def rounded(places_, size, share):
    """Block-aligned area to replace (x, y, width, height): everything, or share of the letter's height each way."""
    if not share:
        return 0, 0, size[0], size[1]
    cx, cy, height, _ = places_[0]
    half = height * share
    x0, y0 = int((cx - half) // 4 * 4), int((cy - half) // 4 * 4)
    return x0, y0, int(-(-(cx + half) // 4) * 4) - x0, int(-(-(cy + half) // 4) * 4) - y0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--romfs", type=Path, required=True)
    parser.add_argument("--oodle", type=Path, required=True)
    parser.add_argument("--preview", type=Path)
    args = parser.parse_args()
    oodle = ctypes.WinDLL(str(args.oodle)).OodleLZ_Decompress
    oodle.restype = ctypes.c_ssize_t
    oodle.argtypes = [ctypes.c_char_p, ctypes.c_ssize_t] * 2 + [ctypes.c_int] * 3 + \
        [ctypes.c_void_p, ctypes.c_ssize_t] + [ctypes.c_void_p] * 3 + [ctypes.c_ssize_t, ctypes.c_int]
    archive = args.romfs / "arc" / "data.trpfs"
    offsets, found = pack_offsets(archive), {}
    with open(archive, "rb") as f:
        for pack in PACKS:
            at, size = offsets[name_hash(pack)]
            f.seek(at)
            for data in files(f.read(size), oodle):
                for name, width, height, log2, kind, blocks in textures(data):
                    if name in ICONS and kind != BC4 or name in PANELS:
                        blocks = untile(blocks, width, height, log2, 8 if kind == BC4 else 16)
                        found[fnv64(blocks)] = (name, width, height, kind, blocks)
    missing = (set(ICONS) | set(PANELS)) - {name for name, *_ in found.values()}
    if missing:
        raise SystemExit("not found: " + ", ".join(sorted(missing)))

    arrays, rows, cells = {}, [], []
    row = lambda key, width, height, area, kind, pointers, name: rows.append(
        f"    {{UINT64_C({key:#018x}), {width}, {height}, {', '.join(map(str, area))}, {kind}, {{{', '.join(pointers)}}}}}, /* {name} */")
    for key, (name, width, height, kind, blocks) in sorted(found.items(), key=lambda item: (item[1][0], item[0])):
        columns, lines, colour = (width + 3) // 4, (height + 3) // 4, kind == BC3
        if name in PANELS:
            sheets = [bc4_decode(blocks, columns, lines, 8 if kind == BC4 else 16, 0) for _ in (0, 1)]
            for *area, what in PANELS[name]:
                assert not any(v % 4 for v in area)
                x, y, w, h = area
                data = [bc4_encode(panel(what, area, style)) for style in (0, 1)]
                for sheet, blocks_ in zip(sheets, data):
                    sheet[y:y + h, x:x + w] = bc4_decode(blocks_, w // 4, h // 4, 8, 0)
                playstation, xbox = (arrays.setdefault(d, f"za_icon_{len(arrays)}") for d in data)
                row(key, width, height, area, kind, (playstation, playstation, xbox, xbox), name)
            cells += [Image.fromarray(sheet) for sheet in sheets]
            continue
        letter, shape = (bc4_decode(blocks, columns, lines, 16, first) for first in (0, 8))
        if colour:
            shape, rgb = letter, bc1_decode(blocks, columns, lines)
            letter = rgb.mean(2).astype(np.uint8)
        spots = places(name, letter, shape, len(ICONS[name]))
        x, y, w, h = rounded(spots, (columns * 4, lines * 4),
                             {"grpt": .8, "phot": .62}.get(name[:4]))
        if colour:
            button = rgb[y:y + h, x:x + w].reshape(-1, 3)
            order = button.astype(int).sum(1).argsort()
            ink, paper = button[order[0]], button[order[-1]]
        pointers = []
        for style in (0, 1):
            for cross in (False, True):
                symbols = [pair[style] for pair in ICONS[name]]
                if cross and name.startswith(CONFIRM):
                    symbols = [SWAP[s] for s in symbols]
                image = Image.new("L", (columns * 4 * SS, lines * 4 * SS), 255)
                d = ImageDraw.Draw(image)
                for symbol, (cx, cy, size, room) in zip(symbols, spots):
                    draw(d, symbol, cx * SS, cy * SS, size * SS, room * SS)
                pixels = np.array(image.resize((columns * 4, lines * 4), Image.BOX))[y:y + h, x:x + w]
                data = bc1_encode(pixels, ink, paper) if colour else bc4_encode(pixels)
                pointers.append(arrays.setdefault(data, f"za_icon_{len(arrays)}"))
                if args.preview and (cross is False or pointers[-1] != pointers[-2]):
                    full = letter.copy()
                    full[y:y + h, x:x + w] = pixels if colour else bc4_decode(data, w // 4, h // 4, 8, 0)
                    a = shape.astype(float) / 255
                    if name.startswith("grptext"):
                        full, a = full[:, max(0, x - 60):x + w + 60], a[:, max(0, x - 60):x + w + 60]
                    cells.append(Image.fromarray((full * a + 90 * (1 - a)).astype(np.uint8)))
        row(key, width, height, (x, y, w, h), kind, pointers, name)

    text = ["/* GENERATED by ps5/scripts/gen-za-icons.py - do not edit.",
            " * Button symbols drawn by that script (BC4 blocks, or BC1 for the colour icon) for the game's icon textures. */",
            "#ifndef POKOPIA_ZA_BUTTON_ICONS_H", "#define POKOPIA_ZA_BUTTON_ICONS_H", "", "#include <stdint.h>", ""]
    for data, name in arrays.items():
        text.append(f"static const uint8_t {name}[{len(data)}] = {{")
        text += ["    " + " ".join(f"{b:#04x}," for b in data[i:i + 16]) for i in range(0, len(data), 16)]
        text.append("};")
    text += ["", "typedef struct { /* one area of a texture; the areas of the same texture follow each other */",
             "    uint64_t hash; /* FNV-1a over the texture's blocks as 64-bit words */",
             "    uint16_t texture_width, texture_height, x, y, width, height;",
             "    uint16_t format; /* what is replaced: 0 the first channel of BC5, 1 the colours of BC3, 2 all of BC4 */",
             "    const uint8_t *blocks[4]; /* PlayStation, the same with Cross confirming, Xbox, the same with A confirming */",
             "} ZaButtonIcon;", "", "static const ZaButtonIcon za_button_icons[] = {"] + rows + ["};", "", "#endif", ""]
    OUT.write_text("\n".join(text), encoding="utf-8", newline="\n")
    print(f"{len(rows)} textures, {len(arrays)} symbols, {sum(map(len, arrays))} bytes")
    if args.preview:
        wide = 14
        cell = 132
        sheet = Image.new("L", (wide * cell, -(-len(cells) // wide) * cell), 60)
        for i, c in enumerate(cells):
            s = min(3, (cell - 4) / max(c.size))
            sheet.paste(c.resize((int(c.width * s), int(c.height * s)), Image.BILINEAR), (i % wide * cell, i // wide * cell))
        sheet.save(args.preview)


if __name__ == "__main__":
    main()
