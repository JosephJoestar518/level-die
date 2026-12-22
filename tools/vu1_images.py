"""VU1 microcode images rebuilt from the owner's disc, so a fresh checkout compiles every known one (vu1_recomp).

Each image the port has met (a 16 KB snapshot of VU1 micro memory, saved as vu1_<hash>.bin by PS2X_VU1_CAPTURE or in
logs/vu1_missing) is made of pieces of the boot ELF's microcode uploads. recomp/vu1_images.txt keeps only where each
piece comes from (offsets, no game bytes), one line per image: <hash> <dest>:<length>:<elf offset> ...

    python -I tools/vu1_images.py learn <SLUS_215.03> <dir> [dir ...]   add new images found in these folders
    python -I tools/vu1_images.py make <SLUS_215.03> <out dir>           write every listed image (hash-checked)
"""
import sys
from pathlib import Path

RECIPES = Path(__file__).resolve().parent.parent / "recomp" / "vu1_images.txt"
SIZE = 0x4000


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def read_recipes():
    recipes = {}
    if RECIPES.exists():
        for line in RECIPES.read_text().splitlines():
            if line.strip() and not line.startswith("#"):
                name, *pieces = line.split()
                recipes[name] = [tuple(int(v, 16) for v in p.split(":")) for p in pieces]
    return recipes


def build(elf, pieces):
    image = bytearray(SIZE)
    for dest, length, offset in pieces:
        image[dest:dest + length] = elf[offset:offset + length]
    return bytes(image)


def decompose(elf, image):
    """Greedy longest ELF matches over the image's non-zero 8-byte pairs; None if some pair is not in the ELF."""
    pieces, pos = [], 0
    while pos < SIZE:
        if image[pos:pos + 8] == bytes(8):
            pos += 8
            continue
        lo, hi = 0, SIZE - pos  # longest prefix (multiple of 8) found in the ELF
        while lo < hi:
            mid = min(hi, (lo + hi + 15) // 16 * 8)
            if elf.find(image[pos:pos + mid]) >= 0:
                lo = mid
            else:
                hi = mid - 8
        if lo == 0:
            return None
        pieces.append((pos, lo, elf.find(image[pos:pos + lo])))
        pos += lo
    return pieces


def learn(elf, dirs):
    recipes = read_recipes()
    added = 0
    for folder in dirs:
        for path in sorted(Path(folder).glob("vu1_*.bin")):
            name = path.stem[4:]
            image = path.read_bytes()
            if name in recipes or len(image) != SIZE:
                continue
            pieces = decompose(elf, image)
            if pieces is None or build(elf, pieces) != image:
                print(f"{name}: not made of the disc's microcode (a half-written snapshot?), skipped")
                continue
            recipes[name] = pieces
            added += 1
            print(f"{name}: added ({len(pieces)} pieces)")
    lines = ["# VU1 micro memory images as pieces of SLUS_215.03 (tools/vu1_images.py): hash dest:length:elf_offset"]
    lines += [name + " " + " ".join(f"{d:x}:{n:x}:{o:x}" for d, n, o in recipes[name]) for name in sorted(recipes)]
    RECIPES.write_text("\n".join(lines) + "\n")
    print(f"{added} new, {len(recipes)} in {RECIPES.name}")
    return 0


def make(elf, out):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    recipes = read_recipes()
    for name, pieces in recipes.items():
        image = build(elf, pieces)
        if f"{fnv1a64(image):016x}" != name:
            print(f"{name}: rebuilt image has another hash (wrong disc?)")
            return 1
        (out / f"vu1_{name}.bin").write_bytes(image)
    print(f"{len(recipes)} images in {out}")
    return 0


def main(argv):
    if len(argv) < 3 or argv[0] not in ("learn", "make"):
        print(__doc__)
        return 2
    elf = Path(argv[1]).read_bytes()
    return learn(elf, argv[2:]) if argv[0] == "learn" else make(elf, argv[2])


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
