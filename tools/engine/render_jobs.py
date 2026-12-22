"""Draws the VU1 jobs of an engine export (GODHAND_ENGINE_VU_OBJ) as the game projects them.
usage: render_jobs.py <export> <out.png> [stamp]   (default: the first update in the file)"""
import sys
from PIL import Image, ImageDraw
jobs = []
for line in open(sys.argv[1]):
    p = line.split()
    if p[0] == "j":
        jobs.append((int(p[1]), p[2], [float(x) for x in p[3:19]], []))
    elif p[0] == "p":
        jobs[-1][3].append((float(p[1]), float(p[2]), float(p[3]), int(p[4], 16)))
stamp = int(sys.argv[3]) if len(sys.argv) > 3 else jobs[0][0]
W, H = 1024, 448  # the 512x224 field around GS (2048, 2048)
tris = []
for job_stamp, kind, m, vertices in jobs:
    if job_stamp != stamp:
        continue
    pts = []
    for x, y, z, flags in vertices:
        c = [m[k] * x + m[4 + k] * y + m[8 + k] * z + m[12 + k] for k in range(4)]
        # shortcut: triangles touching the near plane are dropped, not clipped; a real renderer clips them
        pts.append(None if c[3] <= 0.05 else ((c[0] / c[3] - 1792) / 512 * W, (c[1] / c[3] - 1936) / 224 * H, c[3], flags))
    for i in range(2, len(pts)):
        a, b, c = pts[i - 2], pts[i - 1], pts[i]
        if a and b and c and not c[3] & 0x8000 and all(abs(q[0]) < 6000 and abs(q[1]) < 6000 for q in (a, b, c)):
            tris.append((max(a[2], b[2], c[2]), kind, a, b, c))
tris.sort(key=lambda t: -t[0])
img = Image.new("RGB", (W, H), (30, 30, 40))
draw = ImageDraw.Draw(img)
for depth, kind, a, b, c in tris:
    g = max(50, min(235, int(240 - depth * 3)))
    draw.polygon([a[:2], b[:2], c[:2]], fill=(g, g, g) if kind == "s" else (g, int(g * 0.8), int(g * 0.6)), outline=(20, 20, 20))
img.save(sys.argv[2])
print(len(tris), "triangles of update", stamp)
