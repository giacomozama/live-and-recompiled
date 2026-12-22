"""A contact sheet of .glb models (a quick software render, three quarter view), to tell them apart:
glb_sheet.py out.png a.glb b.glb ..."""
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

sys.path.insert(0, os.path.dirname(__file__))
from glb import Glb

CELL = 256


def render(path):
    g = Glb(path)
    prims = g.primitives()
    allpos = np.concatenate([p["pos"] for p in prims])
    lo, hi = allpos.min(0), allpos.max(0)
    centre = (lo + hi) / 2
    size = float(np.max(hi - lo)) or 1.0
    ang_y, ang_x = np.radians(35), np.radians(25)
    cy, sy, cx, sx = np.cos(ang_y), np.sin(ang_y), np.cos(ang_x), np.sin(ang_x)
    ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    rx = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])
    r = rx @ ry
    im = Image.new("RGB", (CELL, CELL), (40, 56, 100))
    dr = ImageDraw.Draw(im)
    tris = []
    for p in prims:
        mat = p["material"]
        tex = g.image(mat[2]) if mat[2] is not None else None
        v = (p["pos"] - centre) @ r.T
        n = p["nrm"] @ r.T
        for t in p["idx"].reshape(-1, 3):
            a, b, c = v[t]
            nn = n[t].mean(0)
            if nn[2] < -0.2 and False:
                continue
            if tex is not None:
                uv = p["uv"][t].mean(0)
                col = np.array(tex.getpixel((int(np.clip(uv[0], 0, 0.999) * tex.width), int(np.clip(uv[1], 0, 0.999) * tex.height)))[:3], float)
            else:
                col = np.array(mat[1][:3]) * 255
            lam = 0.45 + 0.55 * max(0.0, float(np.dot(nn / (np.linalg.norm(nn) + 1e-9), [0.3, 0.6, 0.75])))
            tris.append(((a[2] + b[2] + c[2]) / 3, (a, b, c), tuple(int(x) for x in np.clip(col * lam, 0, 255))))
    tris.sort(key=lambda t: t[0])
    s = CELL * 0.8 / size
    for _, (a, b, c), col in tris:
        dr.polygon([tuple(CELL / 2 + np.array([q[0], -q[1]]) * s) for q in (a, b, c)], fill=col)
    dr.text((4, 4), os.path.basename(path)[:-4] + " %.2fx%.2fx%.2f" % tuple(hi - lo), fill=(255, 255, 255))
    return im


out, files = sys.argv[1], sys.argv[2:]
cols = 6
rows = (len(files) + cols - 1) // cols
sheet = Image.new("RGB", (cols * CELL, rows * CELL))
for i, f in enumerate(files):
    sheet.paste(render(f), ((i % cols) * CELL, (i // cols) * CELL))
sheet.save(out)
