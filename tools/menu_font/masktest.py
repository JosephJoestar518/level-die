"""Writes the letter mask of a texture area as a PNG (white = letter), to tune the classifier.

    python masktest.py <file.dds> x0 y0 x1 y1 <out.png> [min_alpha] [max_saturation]
"""
import sys

sys.path.insert(0, __file__.rsplit('\\', 1)[0])
from dds2png import read_dds, write_png  # noqa: E402


def letter_mask(rgba, w, box, min_alpha=112, max_sat=60, max_lum=255):
    x0, y0, x1, y1 = box
    mw, mh = x1 - x0, y1 - y0
    mask = bytearray(mw * mh)
    for y in range(mh):
        for x in range(mw):
            i = ((y0 + y) * w + x0 + x) * 4
            r, g, b, a = rgba[i:i + 4]
            if a >= min_alpha and max(r, g, b) - min(r, g, b) <= max_sat and (r + g + b) // 3 <= max_lum:
                mask[y * mw + x] = 1
    return mw, mh, mask


if __name__ == '__main__':
    path = sys.argv[1]
    box = tuple(int(v) for v in sys.argv[2:6])
    out = sys.argv[6]
    min_alpha = int(sys.argv[7]) if len(sys.argv) > 7 else 112
    max_sat = int(sys.argv[8]) if len(sys.argv) > 8 else 60
    w, h, rgba = read_dds(path)
    mw, mh, mask = letter_mask(rgba, w, box, min_alpha, max_sat)
    write_png(out, mw, mh, bytes(v for m in mask for v in ((255, 255, 255, 255) if m else (0, 0, 0, 255))))
