"""One picture of a run's screenshots (shots.py): python -I tools/test/sheet.py <run folder> [columns] [cell width]"""
import sys
from pathlib import Path

from PIL import Image, ImageDraw

folder = Path(sys.argv[1])
columns, width = int(sys.argv[2]) if len(sys.argv) > 2 else 4, int(sys.argv[3]) if len(sys.argv) > 3 else 480
files = sorted(folder.glob("s_*.png"), key=lambda f: float(f.stem[2:]))
cells = []
for f in files:
    im = Image.open(f)
    cells.append((f.stem[2:], im.resize((width, im.height * width // im.width))))
height = max(im.height for _, im in cells)
out = Image.new("RGB", (columns * width, -(-len(cells) // columns) * height))
for i, (name, im) in enumerate(cells):
    ImageDraw.Draw(im).text((5, 5), name + " s", fill="yellow")
    out.paste(im, (i % columns * width, i // columns * height))
out.save(folder / "sheet.png")
