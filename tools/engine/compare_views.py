"""Accuracy numbers for the native renderer (docs/ENGINE.md, stage 0).

Each input is a screenshot of the comparison window (GODHAND_ENGINE_COMPARE=1): the original picture in the left half, the
native renderer's in the right half, both from the same moment. For each one this prints the mean color error (0-255) and the
share of pixels whose largest channel difference is over the threshold, and writes a difference picture next to it.

    python -I tools/engine/compare_views.py <folder with c_*.bmp> [--threshold 24] [--csv out.csv]

Standard library only: the screenshots are uncompressed 24 or 32-bit BMP files (tools/engine/compare_run.ps1 writes them).
"""
import argparse
import glob
import os
import struct
import sys


def read_bmp(path):
    """Rows top to bottom, each a bytes object of B, G, R triples."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] != b"BM":
        raise ValueError(f"{path}: not a BMP file")
    offset, = struct.unpack_from("<I", data, 10)
    width, height, _planes, bits, compression = struct.unpack_from("<iiHHI", data, 18)
    if bits not in (24, 32) or compression not in (0, 3):
        raise ValueError(f"{path}: only uncompressed 24/32-bit BMP is read (bits {bits}, compression {compression})")
    step = bits // 8
    stride = (width * step + 3) & ~3
    rows = []
    for y in range(abs(height)):
        row = data[offset + y * stride: offset + y * stride + width * step]
        rows.append(row if step == 3 else b"".join(row[i:i + 3] for i in range(0, len(row), 4)))
    if height > 0:
        rows.reverse()  # stored bottom-up
    return width, abs(height), rows


def write_bmp(path, width, rows):
    stride = (width * 3 + 3) & ~3
    pad = b"\0" * (stride - width * 3)
    body = b"".join(row + pad for row in reversed(rows))
    header = b"BM" + struct.pack("<IHHI", 54 + len(body), 0, 0, 54) + struct.pack("<IiiHHIIiiII", 40, width, len(rows), 1, 24, 0, len(body), 2835, 2835, 0, 0)
    with open(path, "wb") as f:
        f.write(header + body)


def compare(path, threshold):
    width, height, rows = read_bmp(path)
    half = width // 2
    total = 0
    over = 0
    diff_rows = []
    for row in rows:
        left, right = row[:half * 3], row[half * 3: half * 6]
        diffs = bytes(abs(a - b) for a, b in zip(left, right))
        total += sum(diffs)
        # A pixel's difference is its largest channel difference.
        worst = bytes(max(diffs[i], diffs[i + 1], diffs[i + 2]) for i in range(0, len(diffs), 3))
        over += sum(1 for value in worst if value > threshold)
        diff_rows.append(b"".join(bytes((min(255, value * 4),)) * 3 for value in worst))
    pixels = half * height
    write_bmp(os.path.splitext(path)[0] + "_diff.bmp", half, diff_rows)
    return {"file": os.path.basename(path), "width": half, "height": height, "mean_error": total / (pixels * 3),
            "percent_over": 100.0 * over / pixels}


def self_check():
    """Two identical halves give zero; a half-black, half-white picture gives 255 and 100%."""
    import tempfile
    folder = tempfile.mkdtemp()
    same = os.path.join(folder, "same.bmp")
    write_bmp(same, 8, [bytes((10, 20, 30)) * 8] * 4)
    result = compare(same, 24)
    assert result["mean_error"] == 0 and result["percent_over"] == 0, result
    opposite = os.path.join(folder, "opposite.bmp")
    write_bmp(opposite, 8, [bytes((0, 0, 0)) * 4 + bytes((255, 255, 255)) * 4] * 4)
    result = compare(opposite, 24)
    assert result["mean_error"] == 255 and result["percent_over"] == 100, result
    print("self-check passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("folder", nargs="?")
    parser.add_argument("--threshold", type=int, default=24)
    parser.add_argument("--csv")
    parser.add_argument("--self-check", action="store_true")
    args = parser.parse_args()
    if args.self_check:
        return self_check()
    if not args.folder:
        parser.error("folder is required")
    files = sorted(f for f in glob.glob(os.path.join(args.folder, "c_*.bmp")) if not f.endswith("_diff.bmp"))
    if not files:
        sys.exit(f"no c_*.bmp screenshots in {args.folder}")
    results = [compare(f, args.threshold) for f in files]
    print(f"{'screenshot':<16}{'size':>12}{'mean error':>12}{'pixels over ' + str(args.threshold):>18}")
    for r in results:
        print(f"{r['file']:<16}{str(r['width']) + 'x' + str(r['height']):>12}{r['mean_error']:>12.2f}{r['percent_over']:>17.1f}%")
    mean = sum(r["mean_error"] for r in results) / len(results)
    share = sum(r["percent_over"] for r in results) / len(results)
    print(f"{'average':<16}{'':>12}{mean:>12.2f}{share:>17.1f}%")
    if args.csv:
        with open(args.csv, "w") as f:
            f.write("file,width,height,mean_error,percent_over\n")
            for r in results:
                f.write(f"{r['file']},{r['width']},{r['height']},{r['mean_error']:.3f},{r['percent_over']:.2f}\n")


if __name__ == "__main__":
    main()
