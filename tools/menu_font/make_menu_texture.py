"""Puts the owner's title menu words into a copy of the title's word texture, as a replacement texture.

    python make_menu_texture.py <replacements dir> <art dir> <out dir>

The title row draws each word from one area of texture 3c3d9530... (the HD pack's copy, 2048x1024): OPTIONS, LOAD
GAME and NEW GAME at the right, and an unused GALLERY below them, which BOSS RUSH takes (src/godhand/boss_rush.cpp).
Each PNG from <art dir> (new_game.png, load_game.png, options.png, boss_rush.png: transparent, glow included) is
scaled to fit its area, keeping its shape, and centred. Alpha is written on the PS2's scale (128 = opaque), as the
HD pack's textures have it. The result is made from the game's art: it stays on the owner's PC.
"""
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dds2png import read_dds, write_png  # noqa: E402

TEXTURE = '3c3d95301f19583f-5939f2f53e701fbd-00006253'
# the areas, from the row's piece coordinates (u, v of ids 0x31..0x39) in the 2048x1024 copy
AREAS = {
    'options.png': (1165, 286, 1833, 451),
    'load_game.png': (1165, 450, 2048, 613),
    'new_game.png': (1165, 613, 1985, 777),
    'boss_rush.png': (1165, 790, 2048, 954),
}


def read_png(path):
    """8-bit RGBA or RGB PNG, non-interlaced."""
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', path
    pos, idat, width = 8, b'', 0
    while pos < len(data):
        length, kind = struct.unpack_from('>I4s', data, pos)
        body = data[pos + 8:pos + 8 + length]
        if kind == b'IHDR':
            width, height, depth, colour, _, _, interlace = struct.unpack('>IIBBBBB', body)
            assert depth == 8 and colour in (2, 6) and interlace == 0, (path, depth, colour, interlace)
            bpp = 4 if colour == 6 else 3
        elif kind == b'IDAT':
            idat += body
        pos += 12 + length
    raw = zlib.decompress(idat)
    stride = width * bpp
    out = bytearray(width * height * 4)
    prev = bytearray(stride)
    for y in range(height):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        for x in range(width):
            px = line[x * bpp:x * bpp + bpp]
            out[(y * width + x) * 4:(y * width + x) * 4 + 4] = px if bpp == 4 else px + b'\xff'
        prev = line
    return width, height, out


def content_box(w, h, rgba, threshold=8):
    xs0, ys0, xs1, ys1 = w, h, -1, -1
    for y in range(h):
        for x in range(w):
            if rgba[(y * w + x) * 4 + 3] > threshold:
                xs0, xs1, ys0, ys1 = min(xs0, x), max(xs1, x), min(ys0, y), max(ys1, y)
    return xs0, ys0, xs1 + 1, ys1 + 1


def sample(w, h, rgba, fx, fy):
    """Bilinear, on premultiplied colour so the transparent edge does not darken."""
    x0, y0 = int(fx), int(fy)
    tx, ty = fx - x0, fy - y0
    acc = [0.0, 0.0, 0.0, 0.0]
    for dx, dy, k in ((0, 0, (1 - tx) * (1 - ty)), (1, 0, tx * (1 - ty)), (0, 1, (1 - tx) * ty), (1, 1, tx * ty)):
        x, y = min(w - 1, max(0, x0 + dx)), min(h - 1, max(0, y0 + dy))
        r, g, b, a = rgba[(y * w + x) * 4:(y * w + x) * 4 + 4]
        acc[0] += r * a * k
        acc[1] += g * a * k
        acc[2] += b * a * k
        acc[3] += a * k
    a = acc[3]
    if a <= 0:
        return 0, 0, 0, 0
    return round(acc[0] / a), round(acc[1] / a), round(acc[2] / a), round(a)


def place(tex, tw, art, area, target=None, ratio=None):
    """Draws the art into the area. target: the original word's box, filled exactly (the row draws every word the
    same size on screen, whatever its width in the texture, so the original's box is what shows right). ratio (for
    BOSS RUSH, which has no original): the x/y scale of LOAD GAME, whose area is as wide; then fitted and centred.
    Returns the x/y scale used."""
    aw, ah, art = art
    cx0, cy0, cx1, cy1 = content_box(aw, ah, art)
    x0, y0, x1, y1 = area
    if target:
        tx0, ty0, tx1, ty1 = target
        sx, sy = (tx1 - tx0) / (cx1 - cx0), (ty1 - ty0) / (cy1 - cy0)
        ox, oy = tx0, ty0
    else:
        sy = (y1 - y0) * 0.93 / (cy1 - cy0)
        sx = sy * ratio
        fit = min(1.0, (x1 - x0) * 0.97 / ((cx1 - cx0) * sx))
        sx, sy = sx * fit, sy * fit
        ox = x0 + ((x1 - x0) - (cx1 - cx0) * sx) / 2
        oy = y0 + ((y1 - y0) - (cy1 - cy0) * sy) / 2
    for y in range(y0, y1):
        for x in range(x0, x1):
            fx = (x + 0.5 - ox) / sx + cx0 - 0.5
            fy = (y + 0.5 - oy) / sy + cy0 - 0.5
            if cx0 - 1 <= fx < cx1 and cy0 - 1 <= fy < cy1:
                r, g, b, a = sample(aw, ah, art, fx, fy)
            else:
                r = g = b = a = 0
            i = (y * tw + x) * 4
            tex[i:i + 4] = bytes((r, g, b, (a * 128 + 127) // 255))
    return sx, sy


def texture_box(tex, tw, area, threshold=8):
    x0, y0, x1, y1 = area
    xs = [x for y in range(y0, y1) for x in range(x0, x1) if tex[(y * tw + x) * 4 + 3] > threshold]
    ys = [y for y in range(y0, y1) for x in range(x0, x1) if tex[(y * tw + x) * 4 + 3] > threshold]
    return min(xs), min(ys), max(xs) + 1, max(ys) + 1


def main(replacements, art_dir, out_dir):
    w, h, tex = read_dds(os.path.join(replacements, TEXTURE + '.dds'))
    assert (w, h) == (2048, 1024), (w, h)
    tex = bytearray(tex)
    done = []
    ratio = 1.0
    for name, area in AREAS.items():
        path = os.path.join(art_dir, name)
        if not os.path.exists(path):
            continue
        art = read_png(path)
        if name == 'boss_rush.png':
            place(tex, w, art, area, ratio=ratio)
        else:
            sx, sy = place(tex, w, art, area, target=texture_box(tex, w, area))
            if name == 'load_game.png':
                ratio = sx / sy
        done.append(name)
    os.makedirs(out_dir, exist_ok=True)
    write_png(os.path.join(out_dir, TEXTURE + '.png'), w, h, bytes(tex))
    print('menu texture written with', ', '.join(done) or 'nothing')


if __name__ == '__main__':
    main(*sys.argv[1:4])
