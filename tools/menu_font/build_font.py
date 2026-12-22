"""Builds GodHandMenu.ttf from the title screen's lettering in the owner's HD pack (local use only).

    python build_font.py <replacements dir> <out.ttf>

Letters: the menu words OPTIONS / LOAD GAME / NEW GAME (O P T I N S L A D G M E W), E3 VERSION (V R), GALLERY (Y),
PRESS START BUTTON (B U, narrowed to the menu words' width), and H made of two I stems and a crossbar. Shapes only:
the cracked fill and the light edge are art, not outline. Lowercase types the same capitals.
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dds2png import read_dds  # noqa: E402
from letters import parts  # noqa: E402
from masktest import letter_mask  # noqa: E402

TEX7 = '82f1dc73bcfcf58f-2bf86b50f14d65c2-00006213.dds'   # the menu words
TEX5 = '3c3d95301f19583f-5939f2f53e701fbd-00006253.dds'   # E3 VERSION, GALLERY
TEX6 = '796af036445245be-6cde4867cf006a10-00006653.dds'   # PRESS START BUTTON


class Bitmap:
    def __init__(self, w, h, rows=None):
        self.w, self.h = w, h
        self.rows = rows if rows is not None else [0] * h   # each row an int, bit x = pixel x

    @classmethod
    def from_pixels(cls, w, h, pixels):
        bm = cls(w, h)
        for i in pixels:
            y, x = divmod(i, w)
            bm.rows[y] |= 1 << x
        return bm

    def get(self, x, y):
        return 0 <= x < self.w and 0 <= y < self.h and (self.rows[y] >> x) & 1

    def crop(self, x0, y0, x1, y1, pad):
        w, h = x1 - x0 + 2 * pad, y1 - y0 + 2 * pad
        out = Bitmap(w, h)
        full = (1 << (x1 - x0)) - 1
        for y in range(y0, y1):
            out.rows[y - y0 + pad] = ((self.rows[y] >> x0) & full) << pad
        return out

    def dilate(self, r):
        full = (1 << self.w) - 1
        horiz = []
        for row in self.rows:
            acc = row
            for k in range(1, r + 1):
                acc |= (row << k) | (row >> k)
            horiz.append(acc & full)
        out = [0] * self.h
        for y in range(self.h):
            acc = 0
            for k in range(-r, r + 1):
                if 0 <= y + k < self.h:
                    acc |= horiz[y + k]
            out[y] = acc
        return Bitmap(self.w, self.h, out)

    def invert(self):
        full = (1 << self.w) - 1
        return Bitmap(self.w, self.h, [~row & full for row in self.rows])

    def close(self, r):
        return self.dilate(r).invert().dilate(r).invert()

    def bbox(self):
        ys = [y for y, row in enumerate(self.rows) if row]
        xs0 = min((row & -row).bit_length() - 1 for row in self.rows if row)
        xs1 = max(row.bit_length() for row in self.rows if row)
        return xs0, ys[0], xs1, ys[-1] + 1

    def stretch_x(self, f):
        w = max(1, int(round(self.w * f)))
        out = Bitmap(w, self.h)
        for y, row in enumerate(self.rows):
            acc = 0
            for x in range(w):
                if (row >> min(self.w - 1, int((x + 0.5) / f))) & 1:
                    acc |= 1 << x
            out.rows[y] = acc
        return out


def fill_thin_holes(bm, max_thickness=0.0, min_area=150):
    """Solid letters: fills the holes that are cracks or the gap inside the light edge (thin, or small), keeping the
    counters of O, A, D, P, R and B (thick). Thickness = area / boundary length."""
    w, h = bm.w, bm.h
    outside = bytearray(w * h)
    stack = [(x, y) for x in range(w) for y in (0, h - 1)] + [(x, y) for y in range(h) for x in (0, w - 1)]
    while stack:
        x, y = stack.pop()
        if 0 <= x < w and 0 <= y < h and not outside[y * w + x] and not bm.get(x, y):
            outside[y * w + x] = 1
            stack += [(x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)]
    seen = bytearray(w * h)
    rows = list(bm.rows)
    for start in range(w * h):
        sy, sx = divmod(start, w)
        if seen[start] or outside[start] or bm.get(sx, sy):
            continue
        hole, edge = [], 0
        stack = [(sx, sy)]
        seen[start] = 1
        while stack:
            x, y = stack.pop()
            hole.append((x, y))
            for nx, ny in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
                if bm.get(nx, ny):
                    edge += 1
                elif 0 <= nx < w and 0 <= ny < h and not seen[ny * w + nx] and not outside[ny * w + nx]:
                    seen[ny * w + nx] = 1
                    stack.append((nx, ny))
        if len(hole) < min_area or len(hole) / max(edge, 1) < max_thickness:
            for x, y in hole:
                rows[y] |= 1 << x
    return Bitmap(w, h, rows)


def letters_of(folder, tex, box, min_alpha, max_sat, close_r, max_lum=255, whole_crop=False):
    """The letter shapes of an area, left to right within lines, each with its box in the area. whole_crop: the
    area's whole mask as one bitmap (padded by 4, as the letters' crops), for a letter that touches a neighbour."""
    w, h, rgba = read_dds(os.path.join(folder, tex))
    mw, mh, mask = letter_mask(rgba, w, box, min_alpha, max_sat, max_lum)
    whole = Bitmap.from_pixels(mw, mh, [i for i in range(mw * mh) if mask[i]]).close(close_r)
    if whole_crop:
        return whole.crop(0, 0, mw, mh, 4)
    flat = bytearray(mw * mh)
    for y, row in enumerate(whole.rows):
        x = 0
        while row:
            if row & 1:
                flat[y * mw + x] = 1
            row >>= 1
            x += 1
    every = parts(mw, mh, flat, min_area=20)
    found = [p for p in every if p['area'] >= 400]
    heights = sorted(p['box'][3] - p['box'][1] for p in found)
    tall = heights[len(heights) // 2] * 0.6
    found = [p for p in found if p['box'][3] - p['box'][1] >= tall]
    line_h = heights[len(heights) // 2]
    found.sort(key=lambda p: (round((p['box'][1] + p['box'][3]) / 2 / line_h), p['box'][0]))
    out = []
    for p in found:
        x0, y0, x1, y1 = p['box']
        # pieces a crack cut off (the top of a U's arm) belong to the letter whose box holds them
        pixels = list(p['pixels'])
        for q in every:
            if q is not p and q['box'][0] >= x0 - 2 and q['box'][2] <= x1 + 2 and q['box'][1] >= y0 - 2 and q['box'][3] <= y1 + 2:
                pixels += q['pixels']
        bm = Bitmap.from_pixels(mw, mh, pixels).crop(x0, y0, x1, y1, 4)
        out.append({'bm': bm, 'box': p['box']})
    return out


def trace(bm):
    """Pixel-edge loops of a bitmap, inside on the right going round (y down), as point lists."""
    edges = {}
    for y in range(bm.h):
        for x in range(bm.w):
            if not bm.get(x, y):
                continue
            if not bm.get(x, y - 1):
                edges.setdefault((x, y), []).append((x + 1, y))
            if not bm.get(x + 1, y):
                edges.setdefault((x + 1, y), []).append((x + 1, y + 1))
            if not bm.get(x, y + 1):
                edges.setdefault((x + 1, y + 1), []).append((x, y + 1))
            if not bm.get(x - 1, y):
                edges.setdefault((x, y + 1), []).append((x, y))
    loops = []
    while edges:
        start = next(iter(edges))
        loop = [start]
        cur = start
        while True:
            nexts = edges.get(cur)
            if not nexts:
                break
            nxt = nexts.pop()
            if not nexts:
                del edges[cur]
            if nxt == start:
                break
            loop.append(nxt)
            cur = nxt
        if len(loop) >= 8:
            loops.append(loop)
    return loops


def smooth(loop, k=2):
    n = len(loop)
    out = []
    for i in range(n):
        sx = sy = 0.0
        for j in range(-k, k + 1):
            px, py = loop[(i + j) % n]
            sx += px
            sy += py
        out.append((sx / (2 * k + 1), sy / (2 * k + 1)))
    return out


def rdp(points, eps):
    if len(points) < 3:
        return points
    (ax, ay), (bx, by) = points[0], points[-1]
    dx, dy = bx - ax, by - ay
    norm = math.hypot(dx, dy) or 1e-9
    far, index = 0.0, 0
    for i in range(1, len(points) - 1):
        px, py = points[i]
        d = abs(dy * px - dx * py + bx * ay - by * ax) / norm
        if d > far:
            far, index = d, i
    if far <= eps:
        return [points[0], points[-1]]
    return rdp(points[:index + 1], eps)[:-1] + rdp(points[index:], eps)


def simplify_loop(loop, eps):
    # split the closed loop at its two farthest points so RDP keeps the shape
    first = loop[0]
    far = max(range(len(loop)), key=lambda i: (loop[i][0] - first[0]) ** 2 + (loop[i][1] - first[1]) ** 2)
    a = rdp(loop[:far + 1], eps)
    b = rdp(loop[far:] + [loop[0]], eps)
    return a[:-1] + b[:-1]


def area(loop):
    return sum(x0 * y1 - x1 * y0 for (x0, y0), (x1, y1) in zip(loop, loop[1:] + loop[:1])) / 2.0


def outline(bm, cap_px, baseline_px, x_shift_px=0.0):
    """Glyph contours in font units (cap height 700, y up) and the glyph's width in units."""
    scale = 700.0 / cap_px
    x0, _, x1, _ = bm.bbox()
    contours = []
    for loop in trace(bm):
        pts = simplify_loop(smooth(loop), 0.45)
        if len(pts) < 3 or abs(area(pts)) < 30:
            continue
        contours.append([((px - x0) * scale, (baseline_px - py) * scale) for px, py in pts])
    # TrueType: outer contours clockwise with y up
    biggest = max(contours, key=lambda c: abs(area(c)))
    if area(biggest) > 0:
        contours = [list(reversed(c)) for c in contours]
    return contours, (x1 - x0) * scale


def build(folder, out_path):
    from fontTools.fontBuilder import FontBuilder
    from fontTools.pens.ttGlyphPen import TTGlyphPen

    # The dark fill only (lum cap): the light edge and the glow left out, so every letter stands apart and keeps its
    # counters. Picked by place (boxes printed while building this).
    menu = letters_of(folder, TEX7, (0, 476, 1024, 1024), 112, 80, 1, 190)
    assert len(menu) == 22, ('menu letters', len(menu))
    version = letters_of(folder, TEX5, (1400, 130, 2048, 260), 100, 80, 1, 150)   # E 3 V E R S I O N
    assert len(version) == 9, ('E3 VERSION letters', len(version))
    gallery = [g for g in letters_of(folder, TEX5, (1200, 800, 1900, 940), 100, 80, 1, 150)
               if g['box'][2] - g['box'][0] < 200]                                    # G A L L E R Y (no glow band)
    assert len(gallery) == 7, ('GALLERY letters', len(gallery))
    press = [g for g in letters_of(folder, TEX6, (300, 1390, 1700, 1580), 96, 80, 1, 190)
             if g['box'][3] - g['box'][1] > 80]                                       # ... B U T T O N, whole ones
    button = press[-6:]
    assert len(button) == 6

    def line_metrics(group):
        tops = sorted(g['box'][1] for g in group)
        bottoms = sorted(g['box'][3] for g in group)
        top, bottom = tops[len(tops) // 2], bottoms[len(bottoms) // 2]
        return bottom - top, bottom

    picks = {}
    # menu words: three lines; metrics per line
    lines = [menu[0:7], menu[7:15], menu[15:22]]
    for line, text in zip(lines, ('OPTIONS', 'LOADGAME', 'NEWGAME')):
        cap, base = line_metrics(line)
        for g, ch in zip(line, text):
            if ch not in picks:
                picks[ch] = (g, cap, base, 1.0)
    cap, base = line_metrics(version)
    picks['V'] = (version[2], cap, base, 1.0)
    # W: the menu's W is overlapping strokes whose gaps carry the same dark fill (only thin light lines part them), so
    # its traced fill is a solid block (the owner: "why is the w a solid color?"). Two of this V, overlapped to the menu
    # W's width (its box against its line's cap height), make a W with open notches.
    v = version[2]
    w_menu = next(g for g, ch in zip(menu[15:22], 'NEWGAME') if ch == 'W')
    vbm, vw = v['bm'], v['box'][2] - v['box'][0]
    menu_cap = line_metrics(menu[15:22])[0]
    target = int(round((w_menu['box'][2] - w_menu['box'][0]) / menu_cap * cap))
    shift = max(1, target - vw)
    wbm = Bitmap(vbm.w + shift, vbm.h, [row | (row << shift) for row in vbm.rows])
    picks['W'] = ({'bm': wbm, 'box': (v['box'][0], v['box'][1], v['box'][0] + target, v['box'][3])}, cap, base, 1.0)
    picks['R'] = (version[4], cap, base, 1.0)
    cap, base = line_metrics(gallery)
    picks['Y'] = (gallery[6], cap, base, 1.0)
    # B and U: as wide as the menu words' letters, judged by their N against PRESS START's N
    cap_b, base_b = line_metrics(press)
    n_menu, cap_menu = picks['N'][0], picks['N'][1]
    n_press = button[5]
    ratio_menu = (n_menu['box'][2] - n_menu['box'][0]) / cap_menu
    ratio_press = (n_press['box'][2] - n_press['box'][0]) / cap_b
    narrow = ratio_menu / ratio_press
    picks['B'] = (button[0], cap_b, base_b, narrow)
    # U: the top of its right arm touches the next T, so it went with the T's piece and the U was cut (the owner:
    # "dont cut the u like that"). Here the U is everything of the mask inside its box, as the mask shows it.
    u = button[1]
    ux0, uy0, ux1, uy1 = u['box']
    whole = letters_of(folder, TEX6, (300 + ux0 - 2, 1390 + uy0 - 6, 300 + ux1 + 2, 1390 + uy1 + 2), 96, 80, 1, 190,
                       whole_crop=True)
    picks['U'] = ({'bm': whole, 'box': (ux0 - 2, uy0 - 6, ux1 + 2, uy1 + 2)}, cap_b, base_b, narrow)

    # H: two I stems as far apart as N is wide, joined by a crossbar (bitmap, so one outline)
    i_glyph, cap_i, base_i, _ = picks['I']
    n_glyph = picks['N'][0]
    ibm = i_glyph['bm']
    iw = ibm.w
    hw = (n_glyph['box'][2] - n_glyph['box'][0]) + 8
    hbm = Bitmap(hw, ibm.h)
    for y, row in enumerate(ibm.rows):
        hbm.rows[y] = row | (row << (hw - iw))
    # the stem's edges at mid height
    mid = ibm.h // 2
    row = ibm.rows[mid]
    stem_r = row.bit_length()
    top_y = i_glyph['box'][1] - 4  # crop pad
    bar_mid = int(round(4 + cap_i * 0.5))
    bar_half = max(2, int(round(cap_i * 0.065)))
    for y in range(bar_mid - bar_half, bar_mid + bar_half):
        bar = ((1 << (hw - iw + (row & -row).bit_length() - 1 + 2)) - 1) & ~((1 << (stem_r - 2)) - 1)
        hbm.rows[y] |= bar
    picks['H'] = ({'bm': hbm, 'box': (0, i_glyph['box'][1], hw, i_glyph['box'][3])}, cap_i, base_i, 1.0)
    del top_y

    # The letters the game never drew (the owner: "make the missing letters too"), cut and joined from its own ones, in
    # each source letter's crop (padded by 4), with that letter's cap height and baseline.
    def size(g):
        return g['box'][2] - g['box'][0], g['box'][3] - g['box'][1]

    def band(x0, x1):
        return ((1 << max(x1, 0)) - 1) & ~((1 << max(x0, 0)) - 1)

    def clear(bm, x0, y0, x1, y1):
        rows = list(bm.rows)
        for y in range(max(0, y0), min(bm.h, y1)):
            rows[y] &= ~band(x0, x1)
        return Bitmap(bm.w, bm.h, rows)

    def keep(bm, x0, y0, x1, y1):
        return Bitmap(bm.w, bm.h, [row & band(x0, x1) if y0 <= y < y1 else 0 for y, row in enumerate(bm.rows)])

    def onto(w, h, *layers):
        """A canvas w x h with each (bitmap, dx, dy) ORed in."""
        rows = [0] * h
        for bm, dx, dy in layers:
            for y, row in enumerate(bm.rows):
                if 0 <= y + dy < h and row:
                    rows[y + dy] |= (row << dx) if dx >= 0 else (row >> -dx)
        return Bitmap(w, h, rows)

    def stem_right(bm, y):
        row = bm.rows[y]
        x = (row & -row).bit_length() - 1
        while (row >> x) & 1:
            x += 1
        return x

    def entry(bm, like):
        g, cap, base, f = like
        return ({'bm': bm, 'box': g['box']}, cap, base, f)

    # C: G without its spur and bar
    g = picks['G'][0]
    w, h = size(g)
    picks['C'] = entry(clear(g['bm'], 4 + int(w * 0.58), 4 + int(h * 0.42), g['bm'].w, 4 + int(h * 0.86)), picks['G'])
    # F: E without its bottom arm, keeping the stem's foot serif
    e = picks['E'][0]
    w, h = size(e)
    foot = stem_right(e['bm'], 4 + int(h * 0.3)) + int(h * 0.12)
    picks['F'] = entry(clear(e['bm'], foot, 4 + int(h * 0.72), e['bm'].w, e['bm'].h), picks['E'])
    # J: U without its left arm above the bowl
    u = picks['U'][0]
    w, h = size(u)
    picks['J'] = entry(clear(u['bm'], 0, 0, 4 + int(w * 0.48), 4 + int(h * 0.6)), picks['U'])
    # X: V's top half over an upside-down V's bottom half (its top serifs become the feet)
    v = version[2]
    vb = v['bm']
    xbm = Bitmap(vb.w, vb.h, [row if y < vb.h // 2 else vb.rows[vb.h - 1 - y] for y, row in enumerate(vb.rows)])
    picks['X'] = ({'bm': xbm, 'box': v['box']},) + picks['V'][1:]
    # K: an I (E3 VERSION's) and the right half of that X, from the stem out
    i5 = version[6]
    wi, hi = size(i5)
    wx, hx = size(v)
    stem = stem_right(i5['bm'], 4 + hi // 2)
    arms = keep(xbm, 4 + wx // 2, 0, xbm.w, xbm.h)
    dx = stem - 2 - (4 + wx // 2)
    kbm = onto(i5['bm'].w + xbm.w, i5['bm'].h, (i5['bm'], 0, 0), (arms, dx, v['box'][1] - i5['box'][1]))
    picks['K'] = ({'bm': kbm, 'box': i5['box']},) + picks['V'][1:]
    # Q: O (E3 VERSION's) and the lower part of R's leg as the tail, under its middle
    o5, r5 = version[7], version[4]
    wo, ho = size(o5)
    wr, hr = size(r5)
    leg = keep(r5['bm'], 4 + int(wr * 0.5), 4 + int(hr * 0.62), r5['bm'].w, r5['bm'].h)
    tail_dx = int(wo * 0.45) - int(wr * 0.5)
    tail_dy = int(ho * 0.80) - int(hr * 0.62)
    qbm = onto(o5['bm'].w + wr, o5['bm'].h + int(ho * 0.3), (o5['bm'], 0, 0), (leg, tail_dx, tail_dy))
    picks['Q'] = ({'bm': qbm, 'box': o5['box']},) + picks['V'][1:]
    # Z: T's top bar, L's bottom arm stretched to it, and a diagonal as thick as a stem
    t, l_ = picks['T'][0], picks['L'][0]
    wt, ht = size(t)
    wl, hl = size(l_)
    top = keep(t['bm'], 0, 0, t['bm'].w, 4 + int(ht * 0.24))
    bottom = keep(l_['bm'], 0, 4 + int(hl * 0.76), l_['bm'].w, l_['bm'].h).stretch_x(wt / wl)
    zbm = onto(t['bm'].w + 8, t['bm'].h, (top, 0, 0), (bottom, 0, ht - hl))
    thick = (stem_right(t['bm'], 4 + ht // 2) - ((t['bm'].rows[4 + ht // 2] & -t['bm'].rows[4 + ht // 2]).bit_length() - 1)) * 1.25
    y0, y1 = 4 + int(ht * 0.18), 4 + int(ht * 0.82)
    xr, xl = 4 + wt - thick / 2 - wt * 0.05, 4 + thick / 2 + wt * 0.05
    for y in range(y0, y1):
        c = xr + (xl - xr) * (y - y0) / (y1 - y0)
        zbm.rows[y] |= band(int(c - thick / 2), int(c + thick / 2))
    picks['Z'] = entry(zbm, picks['T'])

    # spacing from the menu words: the median gap between neighbouring letters, and LOAD GAME's word space
    gaps = []
    for line in lines:
        for a, b in zip(line, line[1:]):
            gaps.append(b['box'][0] - a['box'][2])
    gaps.sort()
    gap_px = gaps[len(gaps) // 2]
    load = lines[1]
    space_px = load[4]['box'][0] - load[3]['box'][2]
    cap_menu_line = line_metrics(lines[0])[0]
    unit = 700.0 / cap_menu_line
    side = 30  # tight, as the menu words look with their light edge (the gap between fills is wider)
    space_width = int(round((space_px - gap_px) * unit * 0.6)) + 2 * side

    order = sorted(picks)
    glyph_order = ['.notdef', 'space'] + order
    fb = FontBuilder(1000, isTTF=True)
    fb.setupGlyphOrder(glyph_order)
    cmap = {32: 'space'}
    for ch in order:
        cmap[ord(ch)] = ch
        cmap[ord(ch.lower())] = ch
    fb.setupCharacterMap(cmap)
    glyphs, metrics = {}, {}
    empty = TTGlyphPen(None)
    glyphs['.notdef'] = empty.glyph()
    metrics['.notdef'] = (500, 0)
    glyphs['space'] = TTGlyphPen(None).glyph()
    metrics['space'] = (space_width, 0)
    for ch in order:
        g, cap, base, f = picks[ch]
        bm = fill_thin_holes(g['bm'] if f == 1.0 else g['bm'].stretch_x(f))
        # baseline in the crop: line baseline minus the crop's top (crop padded by 4)
        base_in_crop = base - g['box'][1] + 4
        contours, width = outline(bm, cap, base_in_crop)
        pen = TTGlyphPen(None)
        for c in contours:
            pen.moveTo((round(c[0][0] + side), round(c[0][1])))
            for x, y in c[1:]:
                pen.lineTo((round(x + side), round(y)))
            pen.closePath()
        glyphs[ch] = pen.glyph()
        metrics[ch] = (int(round(width)) + 2 * side, side)
    fb.setupGlyf(glyphs)
    fb.setupHorizontalMetrics(metrics)
    fb.setupHorizontalHeader(ascent=860, descent=-140)
    fb.setupNameTable({'familyName': 'God Hand Menu', 'styleName': 'Regular',
                       'uniqueFontIdentifier': 'GodHandMenu-Regular-local', 'fullName': 'God Hand Menu',
                       'psName': 'GodHandMenu-Regular',
                       'licenseDescription': 'Traced from the owner\'s copy of the game\'s title art. Personal use only.'})
    fb.setupOS2(sTypoAscender=860, sTypoDescender=-140, usWinAscent=900, usWinDescent=160, sCapHeight=700, sxHeight=700)
    fb.setupPost()
    fb.save(out_path)
    print('letters:', ''.join(order), '| side bearing', side, '| space', space_width, '| B/U narrowed x%.2f' % narrow)


if __name__ == '__main__':
    build(sys.argv[1], sys.argv[2])
