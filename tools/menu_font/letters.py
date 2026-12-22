"""Finds the letters in an HD texture: opaque pixels (alpha >= threshold) grouped into connected parts.

    python letters.py <file.dds> <threshold> [x0 y0 x1 y1]   prints each part's box and size, by text line
"""
import sys
from collections import deque

sys.path.insert(0, __file__.rsplit('\\', 1)[0])
from dds2png import read_dds  # noqa: E402


def mask_of(path, threshold, box=None):
    w, h, rgba = read_dds(path)
    x0, y0, x1, y1 = box or (0, 0, w, h)
    mw, mh = x1 - x0, y1 - y0
    alpha = bytearray(mw * mh)
    for y in range(mh):
        row = (y0 + y) * w
        for x in range(mw):
            alpha[y * mw + x] = rgba[(row + x0 + x) * 4 + 3]
    mask = bytearray(1 if a >= threshold else 0 for a in alpha)
    return mw, mh, mask, alpha, (x0, y0)


def parts(mw, mh, mask, min_area=150):
    seen = bytearray(mw * mh)
    found = []
    for start in range(mw * mh):
        if not mask[start] or seen[start]:
            continue
        seen[start] = 1
        queue = deque([start])
        xs0 = ys0 = 1 << 30
        xs1 = ys1 = -1
        area = 0
        pixels = []
        while queue:
            i = queue.popleft()
            pixels.append(i)
            y, x = divmod(i, mw)
            area += 1
            xs0, xs1, ys0, ys1 = min(xs0, x), max(xs1, x), min(ys0, y), max(ys1, y)
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    nx, ny = x + dx, y + dy
                    if 0 <= nx < mw and 0 <= ny < mh:
                        j = ny * mw + nx
                        if mask[j] and not seen[j]:
                            seen[j] = 1
                            queue.append(j)
        if area >= min_area:
            found.append({'box': (xs0, ys0, xs1 + 1, ys1 + 1), 'area': area, 'pixels': pixels})
    return found


if __name__ == '__main__':
    path, threshold = sys.argv[1], int(sys.argv[2])
    box = tuple(int(v) for v in sys.argv[3:7]) if len(sys.argv) >= 7 else None
    mw, mh, mask, _, (ox, oy) = mask_of(path, threshold, box)
    found = sorted(parts(mw, mh, mask), key=lambda p: (p['box'][1] // 60, p['box'][0]))
    for p in found:
        x0, y0, x1, y1 = p['box']
        print('x %4d-%4d y %4d-%4d  %3dx%3d area %d' % (x0 + ox, x1 + ox, y0 + oy, y1 + oy, x1 - x0, y1 - y0, p['area']))
