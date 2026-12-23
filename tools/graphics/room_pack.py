"""Bakes the VR theater room (tools/graphics/room_layout.py: the furniture from the free .glb asset packs, kept outside
the repository in 3dmodels/, never committed, and the room's shell) into src/runtime/gpu/room.bin, which gpu/room.cpp
embeds. The light is baked here too: every surface is cut into pieces of about 10 cm and each corner is given the light
that falls on it, with soft shadows and bounces (tools/graphics/room_bake.cpp, built with the pinned Zig).

    python3 tools/graphics/room_pack.py [3dmodels dir] [out] [--preview prefix] [--rays n] [--bounces n]

The pack, little endian: 'ROOM', u32 textures, groups, vertices, indices, lights;
  per texture: u32 width, height, png size, the PNG (RGBA)
  per group: u32 texture, first index, index count, door   (one draw each; door 1: the doorway's, left out when the
      vr_room_door setting is off; 2: the wall that fills its hole, drawn when it is off)
  vertices (f32 position[3], u8 bits[4]: normal*127+128 for xyz, w the vertex's bits, f32 uv[2], u8 lit[4]), 28 bytes:
      bits 1 and 2 the gloss (0 to 3), 16 alpha test, 32 emissive, 64 the shell's own look, 128 the doorway (uv.x is its material);
      lit: sqrt(irradiance / 8) of red, green and blue (every light but the screen), sqrt(irradiance / 2) of the screen
  u32 indices, then per light f32 position[3], f32 colour[4] (rgb, intensity), f32 falloff, f32 anchor: the lamp the
  shader gives its highlights to (and the eyes' own, the first)
"""
import hashlib
import io
import math
import os
import struct
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(__file__))
from glb import Glb
import room_layout as layout

F = "Cute_Furniture_Free_glb/Separate_Assets_glb/"
D = "Food_Free_glb/Separate_Assets_glb/"
P = "Indoor_Plants_Free_glb/"
FOLDERS = ["", "Claw_Machine_Free_glb/", F, D, P + "Plants/Flowers/", P + "Plants/Green/", P + "Props/"]
MAX_TEX = 512
EDGE = 0.16  # the longest edge of a triangle that is baked, metres
GRID = 0.1   # the shell's cells

# the shell's materials (the numbers of the renderer's procedural looks) and a colour for the light bounced off each
M_WALL, M_FLOOR, M_RUG, M_WOOD, M_LAMP, M_WINDOW, M_FABRIC, M_CEILING, M_BLACK = 0, 1, 2, 4, 5, 9, 11, 12, 15
SHELL_ALBEDO = {M_WALL: (0.33, 0.20, 0.13), M_FLOOR: (0.16, 0.08, 0.035), M_RUG: (0.12, 0.03, 0.03),
                M_WOOD: (0.07, 0.03, 0.012), M_LAMP: (0, 0, 0), M_WINDOW: (0, 0, 0), M_FABRIC: (0.012, 0.045, 0.025),
                M_CEILING: (0.30, 0.25, 0.20), M_BLACK: (0.005, 0.005, 0.006)}


def find(root, name):
    for f in FOLDERS:
        path = os.path.join(root, f, name + ".glb")
        if os.path.exists(path):
            return path
    raise FileNotFoundError(name)


def shrink(im, limit):
    if max(im.size) <= limit:
        return im
    s = limit / max(im.size)
    size = (max(1, round(im.width * s)), max(1, round(im.height * s)))
    a = np.asarray(im, dtype=np.float32) / 255.0
    pre = Image.fromarray((np.dstack([a[..., :3] * a[..., 3:], a[..., 3:]]) * 255 + 0.5).astype(np.uint8), "RGBA")
    pre = pre.resize(size, Image.LANCZOS)
    b = np.asarray(pre, dtype=np.float32) / 255.0
    al = b[..., 3:]
    rgb = np.where(al > 1e-3, b[..., :3] / np.maximum(al, 1e-3), 0.0)
    return Image.fromarray((np.clip(np.dstack([rgb, al]), 0, 1) * 255 + 0.5).astype(np.uint8), "RGBA")


def rotation(yaw, pitch, roll):
    y, x, z = math.radians(yaw), math.radians(pitch), math.radians(roll)
    ry = np.array([[math.cos(y), 0, math.sin(y)], [0, 1, 0], [-math.sin(y), 0, math.cos(y)]])
    rx = np.array([[1, 0, 0], [0, math.cos(x), -math.sin(x)], [0, math.sin(x), math.cos(x)]])
    rz = np.array([[math.cos(z), -math.sin(z), 0], [math.sin(z), math.cos(z), 0], [0, 0, 1]])
    return ry @ rx @ rz


def lift_parts(q, lifts):
    """How far each vertex of a primitive goes up: its loose part's lift, the parts counted from the lowest."""
    pos, idx = q["pos"], q["idx"].reshape(-1, 3)
    key = {}
    weld = np.array([key.setdefault(tuple(np.round(v, 4)), len(key)) for v in pos])
    parent = list(range(len(key)))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for a, b, c in idx:
        parent[find(weld[a])] = find(weld[b])
        parent[find(weld[b])] = find(weld[c])
    comp = np.array([find(weld[i]) for i in range(len(pos))])
    order = sorted(np.unique(comp), key=lambda c: pos[comp == c, 1].min())
    return np.array([lifts[order.index(c)] if order.index(c) < len(lifts) else 0.0 for c in comp])


class Mesh:
    """Vertices and triangles as they are gathered: position, normal, uv, bits, texture, albedo (linear), and a flag a
    triangle: light goes through it."""

    def __init__(self):
        self.p, self.n, self.uv, self.bits, self.tex, self.alb = [], [], [], [], [], []
        self.tris, self.clear = [], []
        self.count = 0

    def add(self, p, n, uv, bits, tex, alb, tris, clear=False):
        base = self.count
        self.p.append(p), self.n.append(n), self.uv.append(uv)
        self.bits.append(np.full(len(p), bits, np.uint8)), self.tex.append(np.full(len(p), tex, np.int32))
        self.alb.append(alb)
        self.tris.append(tris.astype(np.int64) + base)
        self.clear.append(np.full(len(tris), clear, bool))
        self.count += len(p)

    def done(self):
        cat = lambda a: np.concatenate(a)
        return (cat(self.p), cat(self.n), cat(self.uv), cat(self.bits), cat(self.tex), cat(self.alb), cat(self.tris),
                cat(self.clear))


def quad(origin, u, v, nu, nv):
    """A nu x nv grid of the parallelogram origin + s u + t v: positions, and its triangles."""
    s, t = np.meshgrid(np.linspace(0, 1, nu + 1), np.linspace(0, 1, nv + 1))
    pos = np.asarray(origin) + s.reshape(-1, 1) * np.asarray(u) + t.reshape(-1, 1) * np.asarray(v)
    tris = []
    for j in range(nv):
        for i in range(nu):
            a = j * (nu + 1) + i
            tris += [(a, a + 1, a + nu + 2), (a, a + nu + 2, a + nu + 1)]
    return pos, np.array(tris)


def shell(mesh, white):
    """The room's shell in the layout's numbers: faces looking into the room, a grid of cells each."""
    R, ZB, ZR, Y0, Y1 = layout.R, layout.ZB, layout.ZR, layout.FLOOR, layout.CEIL

    def face(origin, u, v, normal, mat, clear=False, bits=64):
        nu = max(1, int(round(np.linalg.norm(u) / GRID)))
        nv = max(1, int(round(np.linalg.norm(v) / GRID)))
        pos, tris = quad(origin, u, v, nu, nv)
        # wind so the normal faces the room whichever way u x v goes
        if np.dot(np.cross(u, v), normal) < 0:
            tris = tris[:, ::-1]
        n = np.tile(np.asarray(normal, float), (len(pos), 1))
        uv = np.zeros((len(pos), 2))
        uv[:, 0] = mat
        mesh.add(pos, n, uv, bits, white, np.tile(SHELL_ALBEDO.get(mat, (0.2, 0.2, 0.2)), (len(pos), 1)), tris, clear)

    def box(c, h, mat, faces="xXyYzZ"):
        c, h = np.asarray(c, float), np.asarray(h, float)
        spec = {"x": ((-1, 0, 0), 0), "X": ((1, 0, 0), 0), "y": ((0, -1, 0), 1), "Y": ((0, 1, 0), 1),
                "z": ((0, 0, -1), 2), "Z": ((0, 0, 1), 2)}
        for f in faces:
            nrm, ax = spec[f]
            a, b = [i for i in range(3) if i != ax]
            o = c + np.asarray(nrm) * h
            u, v = np.zeros(3), np.zeros(3)
            u[a], v[b] = 2 * h[a], 2 * h[b]
            o = o - u / 2 - v / 2
            face(o, u, v, nrm, mat)

    def curtain(x, y0, y1, zc, half, folds=3, amp=0.035):
        """A drape: a tall sheet whose section is a sine wave (folds waves across its width), both sides shown."""
        nu, nv = 12 * folds, max(1, int(round((y1 - y0) / GRID)))
        z = np.linspace(zc - half, zc + half, nu + 1)
        y = np.linspace(y0, y1, nv + 1)
        gz, gy = np.meshgrid(z, y)
        ph = (gz - (zc - half)) / (2 * half) * folds * 2 * np.pi
        dx = amp * np.sin(ph)
        slope = amp * np.cos(ph) * folds * 2 * np.pi / (2 * half)
        pos = np.stack([x + dx, gy, gz], -1).reshape(-1, 3)
        nrm = np.stack([-np.ones_like(slope), np.zeros_like(slope), slope], -1).reshape(-1, 3)
        nrm /= np.linalg.norm(nrm, axis=1, keepdims=True)
        tris = []
        for j in range(nv):
            for i in range(nu):
                a = j * (nu + 1) + i
                tris += [(a, a + 1, a + nu + 2), (a, a + nu + 2, a + nu + 1)]
        tris = np.array(tris)
        if np.dot(np.cross(pos[tris[0, 1]] - pos[tris[0, 0]], pos[tris[0, 2]] - pos[tris[0, 0]]), nrm[0]) < 0:
            tris = tris[:, ::-1]
        uv = np.zeros((len(pos), 2))
        uv[:, 0] = M_FABRIC
        alb = np.tile(SHELL_ALBEDO.get(M_FABRIC, (0.2, 0.2, 0.2)), (len(pos), 1))
        mesh.add(pos, nrm, uv, 64, white, alb, tris)
        mesh.add(pos - nrm * 0.01, -nrm, uv, 64, white, alb, tris[:, ::-1])

    W = layout.WINDOW
    face((-R, Y0, ZB), (2 * R, 0, 0), (0, Y1 - Y0, 0), (0, 0, 1), M_WALL)         # back wall
    face((-R, Y0, ZR), (2 * R, 0, 0), (0, Y1 - Y0, 0), (0, 0, -1), M_WALL)        # rear wall
    # the left wall round the doorway's hole, and the wall that fills the hole when the door is left out (bit 128 with
    # the shell's 64; light goes through it in the bake, so it does not shade the door)
    D = layout.DOORWAY
    d0, d1, dt = D["z0"] + D["inset"], D["z0"] + D["width"] - D["inset"], Y0 + D["height"] - D["inset"]
    # one grid for the wall, its lines through the hole's edges, the hole's cells left out: no seams to show in the light
    zs = np.unique(np.round(np.concatenate([np.arange(ZB, ZR, GRID), [ZR, d0, d1]]), 6))
    ys = np.unique(np.round(np.concatenate([np.arange(Y0, Y1, GRID), [Y1, dt]]), 6))
    zs = zs[np.concatenate([[True], np.diff(zs) > 0.01])]
    ys = ys[np.concatenate([[True], np.diff(ys) > 0.01])]
    gz, gy = np.meshgrid(zs, ys)
    pos = np.stack([np.full(gz.size, -R), gy.ravel(), gz.ravel()], 1)
    tris = []
    for j in range(len(ys) - 1):
        for i in range(len(zs) - 1):
            zm, ym = (zs[i] + zs[i + 1]) / 2, (ys[j] + ys[j + 1]) / 2
            if d0 < zm < d1 and ym < dt:
                continue
            a = j * len(zs) + i
            tris += [(a, a + 1, a + len(zs) + 1), (a, a + len(zs) + 1, a + len(zs))]
    tris = np.array(tris)
    if np.dot(np.cross(pos[tris[0, 1]] - pos[tris[0, 0]], pos[tris[0, 2]] - pos[tris[0, 0]]), (1, 0, 0)) < 0:
        tris = tris[:, ::-1]
    uv = np.zeros((len(pos), 2))
    uv[:, 0] = M_WALL
    mesh.add(pos, np.tile((1.0, 0, 0), (len(pos), 1)), uv, 64, white, np.tile(SHELL_ALBEDO[M_WALL], (len(pos), 1)), tris)
    face((-R, Y0, d0), (0, 0, d1 - d0), (0, dt - Y0, 0), (1, 0, 0), M_WALL, True, 64 | 128)  # fills the hole
    face((-R, Y0, ZB), (2 * R, 0, 0), (0, 0, ZR - ZB), (0, 1, 0), M_FLOOR)        # floor
    face((-R, Y1, ZB), (2 * R, 0, 0), (0, 0, ZR - ZB), (0, -1, 0), M_CEILING)     # ceiling
    # the right wall round the window's hole
    face((R, Y0, ZB), (0, 0, ZR - ZB), (0, W["y0"] - Y0, 0), (-1, 0, 0), M_WALL)
    face((R, W["y1"], ZB), (0, 0, ZR - ZB), (0, Y1 - W["y1"], 0), (-1, 0, 0), M_WALL)
    face((R, W["y0"], ZB), (0, 0, W["z0"] - ZB), (0, W["y1"] - W["y0"], 0), (-1, 0, 0), M_WALL)
    face((R, W["y0"], W["z1"]), (0, 0, ZR - W["z1"]), (0, W["y1"] - W["y0"], 0), (-1, 0, 0), M_WALL)
    face((R - 0.005, W["y0"], W["z0"]), (0, 0, W["z1"] - W["z0"]), (0, W["y1"] - W["y0"], 0), (-1, 0, 0), M_WINDOW, True)
    # the window's bars, curtains and rod
    zc, yc = (W["z0"] + W["z1"]) / 2, (W["y0"] + W["y1"]) / 2
    t = 0.015  # the frame's bars: half thickness, the cross's and the outer square's alike
    hz, hy = (W["z1"] - W["z0"]) / 2, (W["y1"] - W["y0"]) / 2
    box((R - 0.025, yc, zc), (t, t, hz), M_WOOD)
    box((R - 0.025, yc, zc), (t, hy, t), M_WOOD)
    for yy in (W["y0"] + t, W["y1"] - t):
        box((R - 0.025, yy, zc), (t, t, hz), M_WOOD)
    for zz in (W["z0"] + t, W["z1"] - t):
        box((R - 0.025, yc, zz), (t, hy, t), M_WOOD)
    curtain(R - 0.10, -0.8, 1.1, -0.55, 0.2)
    curtain(R - 0.10, -0.8, 1.1, -2.25, 0.2)
    box((R - 0.10, 1.05, zc), (0.02, 0.02, 1.0), M_BLACK)
    # the rug, the lamp's glow in its bowl, beams across the ceiling
    face((-1.7, Y0 + 0.005, -0.6 - 1.25), (3.4, 0, 0), (0, 0, 2.5), (0, 1, 0), M_RUG)
    lx, ly, lz = layout.LAMP["pos"]
    face((lx - 0.14, 0.17, lz - 0.14), (0.28, 0, 0), (0, 0, 0.28), (0, 1, 0), M_LAMP, True)
    for z in (0.3, -0.9, -2.0):
        box((0, Y1 - 0.07, z), (R, 0.07, 0.08), M_WOOD, "yzZ")


def build(root):
    textures, tex_ids, images = [], {}, []

    def add_texture(im):
        key = hashlib.sha1(im.tobytes() + bytes(str(im.size), "ascii")).hexdigest()
        if key not in tex_ids:
            buf = io.BytesIO()
            im.save(buf, "PNG", optimize=True)
            tex_ids[key] = len(textures)
            textures.append((im.width, im.height, buf.getvalue()))
            images.append(np.asarray(im, dtype=np.float32) / 255.0)
        return tex_ids[key]

    white = add_texture(Image.new("RGBA", (4, 4), (255, 255, 255, 255)))
    cache = {}

    def model(name):
        if name in cache:
            return cache[name]
        g = Glb(find(root, name))
        found = g.primitives()
        # models stand on the floor at y 0 (pictures keep their centre)
        drop = 0.0 if name.startswith("Picture") else min(float(q["pos"][:, 1].min()) for q in found)
        prims = []
        for q in found:
            mname, color, base, emis, alpha_mode = q["material"][:5]
            emissive_factor = q["material"][5] if len(q["material"]) > 5 else None
            if "glass" in mname.lower():
                continue
            bits = 16 if alpha_mode in ("BLEND", "MASK") else 0
            if mname == "window" and name in layout.OUTSIDE_NAMES:  # a tower's windows: lit from within
                bits |= 32
                tex = add_texture(Image.new("RGBA", (4, 4), (150, 120, 70, 255)))
            elif emis is not None and emissive_factor and max(emissive_factor) > 0.3:  # (a faint 0.05 is only a toy's sheen)
                bits |= 32
                tex = add_texture(shrink(g.image(emis), 256))
            elif base is not None:
                tex = add_texture(shrink(g.image(base), MAX_TEX))
            else:  # a plain colour: a texel of it
                c = tuple(int(round(max(0, min(1, v)) * 255)) for v in color)
                tex = add_texture(Image.new("RGBA", (4, 4), c))
            pos = q["pos"].copy()
            pos[:, 1] -= drop
            if name in layout.LIFT:
                pos[:, 1] += lift_parts(q, layout.LIFT[name])
            prims.append(dict(tex=tex, bits=bits, pos=pos, nrm=q["nrm"], uv=q["uv"], idx=q["idx"]))
        cache[name] = prims
        return prims

    mesh = Mesh()
    shell(mesh, white)
    outside = Mesh()

    def place(mesh, pieces):
      for pc in pieces:
          r = rotation(pc.yaw, pc.pitch, pc.roll)
          prims = model(pc.mesh)
          pos_all = [(q["pos"] * pc.scale) @ r.T for q in prims]
          lift = 0.0
          if pc.ground:
              lift = -min(float(v[:, 1].min()) for v in pos_all)
          x = pc.x + (-layout.R if pc.anchor & 1 else 0) + (layout.R if pc.anchor & 2 else 0)
          z = pc.z + (layout.ZB if pc.anchor & 4 else 0) + (layout.ZR if pc.anchor & 8 else 0)
          gloss = layout.GLOSS.get(pc.mesh, 0)
          for q, pos in zip(prims, pos_all):
              pos = pos + np.array([x, pc.y + lift - layout.EYE, z])
              nrm = q["nrm"] @ r.T
              img = images[q["tex"]]
              h, w = img.shape[:2]
              ix = np.clip((q["uv"][:, 0] % 1.0) * w, 0, w - 1).astype(int)
              iy = np.clip((q["uv"][:, 1] % 1.0) * h, 0, h - 1).astype(int)
              alb = img[iy, ix, :3] ** 2.2
              mesh.add(pos, nrm, q["uv"].astype(np.float64), q["bits"] | gloss | (128 if pc.mesh == layout.DOOR else 0), q["tex"], alb, q["idx"].reshape(-1, 3))

    place(mesh, layout.PIECES)
    place(outside, layout.OUTSIDE)
    return textures, white, mesh, outside


def subdivide(p, n, uv, bits, tex, alb, tris, clear, edge):
    """Long triangles split along their longest edge (neighbours share the new vertex) until none is longer than edge."""
    p, n, uv, bits, tex, alb = [list(a) for a in (p, n, uv, bits, tex, alb)]
    tris, clear = [tuple(t) for t in tris], list(clear)
    mid = {}

    def midpoint(a, b):
        key = (min(a, b), max(a, b))
        if key not in mid:
            mid[key] = len(p)
            p.append((p[a] + p[b]) / 2)
            m = n[a] + n[b]
            n.append(m / (np.linalg.norm(m) or 1.0))
            uv.append((uv[a] + uv[b]) / 2), bits.append(bits[a]), tex.append(tex[a]), alb.append((alb[a] + alb[b]) / 2)
        return mid[key]

    out, out_clear = [], []
    work = list(zip(tris, clear))
    while work:
        (a, b, c), cl = work.pop()
        e = [(np.linalg.norm(p[b] - p[a]), 0), (np.linalg.norm(p[c] - p[b]), 1), (np.linalg.norm(p[a] - p[c]), 2)]
        length, which = max(e)
        if length <= edge:
            out.append((a, b, c)), out_clear.append(cl)
            continue
        if which == 0:
            m = midpoint(a, b)
            work += [((a, m, c), cl), ((m, b, c), cl)]
        elif which == 1:
            m = midpoint(b, c)
            work += [((a, b, m), cl), ((a, m, c), cl)]
        else:
            m = midpoint(c, a)
            work += [((a, b, m), cl), ((m, b, c), cl)]
    return (np.array(p), np.array(n), np.array(uv), np.array(bits), np.array(tex), np.array(alb), np.array(out),
            np.array(out_clear))


def light_samples():
    """The lights as the baker takes them: (kind, position or direction, emitter normal, rgb, screen)."""
    L = layout
    rng = np.random.default_rng(7)
    out = []

    def sphere(c, r, k):
        for _ in range(k):
            d = rng.normal(size=3)
            d = d / np.linalg.norm(d) * r * rng.random() ** (1 / 3)
            yield np.asarray(c) + d

    for q in sphere(L.LAMP["pos"], L.LAMP["radius"], 10):
        out.append((0, q, (0, 0, 0), np.asarray(L.LAMP["color"]) * L.LAMP["intensity"] / 10, 0.0))
    # the screen: a grid of points, each an equal share of its area
    nx, ny = 10, 6
    for j in range(ny):
        for i in range(nx):
            q = (-L.SCREEN_WIDTH / 2 + (i + 0.5) / nx * L.SCREEN_WIDTH, -L.SCREEN_HEIGHT / 2 + (j + 0.5) / ny * L.SCREEN_HEIGHT,
                 -L.SCREEN_DIST)
            out.append((0, q, (0, 0, 1), (0, 0, 0), L.SCREEN_RADIANCE * L.SCREEN_WIDTH * L.SCREEN_HEIGHT / (nx * ny)))
    # the sky in the window, and the moon through it
    W = L.WINDOW
    nz, ny = 6, 5
    area = (W["z1"] - W["z0"]) * (W["y1"] - W["y0"])
    for j in range(ny):
        for i in range(nz):
            q = (L.R - 0.01, W["y0"] + (j + 0.5) / ny * (W["y1"] - W["y0"]), W["z0"] + (i + 0.5) / nz * (W["z1"] - W["z0"]))
            out.append((0, q, (-1, 0, 0), np.asarray(L.WINDOW_SKY) * area / (nz * ny), 0.0))
    out.append((1, L.MOON_DIR, (0, 0, 0), L.MOON_IRRADIANCE, 0.0))
    # the ceiling's fill
    nx, nz = 8, 6
    area = 2 * L.R * (L.ZR - L.ZB)
    for j in range(nz):
        for i in range(nx):
            q = (-L.R + (i + 0.5) / nx * 2 * L.R, L.CEIL - 0.01, L.ZB + (j + 0.5) / nz * (L.ZR - L.ZB))
            out.append((0, q, (0, -1, 0), np.asarray(L.CEILING_FILL) * area / (nx * nz), 0.0))
    return out


def bake(p, n, alb, tris, clear, rays, bounces):
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.join(here, "..", "..")
    zig = os.path.join(root, "toolchain", "zig-0.17.0-linux", "zig")
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "room_bake")
        cmd = ([zig, "c++"] if os.path.exists(zig) else ["c++"]) + ["-O3", "-std=c++20", "-pthread",
                                                                       os.path.join(here, "room_bake.cpp"), "-o", exe]
        subprocess.run(cmd, check=True)
        scene = os.path.join(tmp, "scene.bin")
        lights = light_samples()
        with open(scene, "wb") as f:
            f.write(struct.pack("<I", len(p)))
            f.write(np.hstack([p, n, alb]).astype("<f4").tobytes())
            f.write(struct.pack("<I", len(tris)))
            f.write(np.hstack([tris, clear.reshape(-1, 1).astype(np.int64)]).astype("<u4").tobytes())
            f.write(struct.pack("<I", len(lights)))
            for kind, pos, nrm, rgb, scr in lights:
                f.write(struct.pack("<12f", kind, *pos, *nrm, *rgb, scr, 0.0))
        lit = os.path.join(tmp, "lit.bin")
        subprocess.run([exe, scene, lit, str(rays), str(bounces)], check=True)
        return np.fromfile(lit, dtype="<f4").reshape(-1, 4)


def smooth(e, p, n, tris, passes=2, amount=0.6):
    """Each vertex's light moved toward the mean of its neighbours' that face the same way: the bake's noise (a few
    hundred rays a vertex) averaged out over the cells, without leaking round corners."""
    i = np.concatenate([tris[:, 0], tris[:, 1], tris[:, 2], tris[:, 1], tris[:, 2], tris[:, 0]])
    j = np.concatenate([tris[:, 1], tris[:, 2], tris[:, 0], tris[:, 0], tris[:, 1], tris[:, 2]])
    same = (n[i] * n[j]).sum(1) > 0.8
    i, j = i[same], j[same]
    # vertices of separate pieces at one place (a door's patch and the wall round it) are one vertex for the light
    key = np.round(np.hstack([p, n]) * 500).astype(np.int64)
    _, weld = np.unique(key, axis=0, return_inverse=True)
    weld = weld.reshape(-1)
    wcount = np.bincount(weld).astype(np.float64)

    def merged(e):
        s = np.zeros((len(wcount), e.shape[1]))
        np.add.at(s, weld, e)
        return (s / wcount[:, None])[weld]

    e = merged(e)
    for _ in range(passes):
        acc, cnt = np.zeros_like(e), np.zeros(len(e))
        np.add.at(acc, i, e[j])
        np.add.at(cnt, i, 1.0)
        mean = np.where(cnt[:, None] > 0, acc / np.maximum(cnt, 1)[:, None], e)
        e = merged(e * (1 - amount) + mean * amount)
    return e


def encode_lit(e):
    out = np.zeros((len(e), 4), np.uint8)
    out[:, :3] = np.clip(np.sqrt(np.clip(e[:, :3], 0, None) / 8.0) * 255 + 0.5, 0, 255)
    out[:, 3] = np.clip(np.sqrt(np.clip(e[:, 3], 0, None) / 2.0) * 255 + 0.5, 0, 255)
    return out


def write(path, textures, white, p, n, uv, bits, tex, tris, lit):
    # one vertex array, a group of indices a texture
    verts = np.zeros(len(p), dtype=[("p", "<f4", 3), ("b", "u1", 4), ("t", "<f4", 2), ("l", "u1", 4)])
    verts["p"] = p
    verts["b"][:, :3] = np.clip(np.round(n * 127 + 128), 0, 255).astype(np.uint8)
    verts["b"][:, 3] = bits
    verts["t"] = uv
    verts["l"] = lit
    # a group is a texture and whether it is the doorway's: its key is the door's flag over the texture
    tri_tex = tex[tris[:, 0]] + ((bits[tris[:, 0]] & 128) != 0) * 65536 + ((bits[tris[:, 0]] & 64) != 0) * 131072
    order = np.argsort(tri_tex, kind="stable")
    tris, tri_tex = tris[order], tri_tex[order]
    groups, first = [], 0
    for t in np.unique(tri_tex):
        count = int((tri_tex == t).sum()) * 3
        groups.append((int(t) & 65535, first, count, (0, 1, 0, 2)[int(t) >> 16]))
        first += count
    idx = tris.reshape(-1).astype("<u4")
    lamp = layout.LAMP
    with open(path, "wb") as f:
        f.write(b"ROOM" + struct.pack("<IIIII", len(textures), len(groups), len(verts), len(idx), 1))
        for w, h, png in textures:
            f.write(struct.pack("<III", w, h, len(png)) + png)
        for g in groups:
            f.write(struct.pack("<IIII", *g))
        f.write(verts.tobytes() + idx.tobytes())
        f.write(struct.pack("<3f4ff f", *lamp["pos"], *lamp["color"], lamp["intensity"], 0.0, 0.0))
    return verts, groups


def preview(prefix, textures, verts, tris, albedo, lit, tex, bits):
    """The room as the renderer will show it, from the seat looking ahead, left, right and back: Gouraud triangles with a
    depth buffer, the albedo at each corner (the textures' colour there) times the baked light."""
    p = verts["p"].astype(np.float64)
    e = lit.astype(np.float64)
    screen_tint = np.array([0.30, 0.34, 0.44])  # a mid grey screen's light
    irr = e[:, :3] + e[:, 3:4] * screen_tint * 1.5
    col = albedo * irr
    emissive = np.zeros(len(p))
    mat = verts["t"][:, 0]
    proc = (bits & 64) != 0
    glow = np.zeros((len(p), 3))
    glow[proc & (mat == M_LAMP)] = np.array((1.0, 0.7, 0.4))
    glow[proc & (mat == M_WINDOW)] = (0.05, 0.09, 0.2)
    col = 1.0 - np.exp(-(col + glow) * 1.3)
    col = np.clip(col, 0, 1) ** (1 / 2.2)
    W, H = 800, 600
    F = W / 2 / math.tan(math.radians(55))
    for name, yaw in (("front", 0), ("left", 90), ("right", -90), ("back", 180)):
        th = math.radians(yaw)
        f = np.array([-math.sin(th), 0, -math.cos(th)])
        r = np.array([math.cos(th), 0, -math.sin(th)])
        u = np.array([0, 1, 0])
        xc, yc, zc = p @ r, p @ u, p @ f
        z = np.maximum(zc, 1e-3)
        sx, sy = W / 2 + xc / z * F, H / 2 - yc / z * F
        img = np.full((H, W, 3), 0.1)
        zb = np.full((H, W), 1e9)
        for t in tris:
            if (bits[t[0]] & 192) == 192:  # the wall filling the doorway's hole: the door is on
                continue
            if zc[t].min() < 0.05:
                continue
            x, y = sx[t], sy[t]
            x0, x1 = int(max(0, math.floor(x.min()))), int(min(W - 1, math.ceil(x.max())))
            y0, y1 = int(max(0, math.floor(y.min()))), int(min(H - 1, math.ceil(y.max())))
            if x0 > x1 or y0 > y1:
                continue
            den = (y[1] - y[2]) * (x[0] - x[2]) + (x[2] - x[1]) * (y[0] - y[2])
            if abs(den) < 1e-9:
                continue
            gx, gy = np.meshgrid(np.arange(x0, x1 + 1) + 0.5, np.arange(y0, y1 + 1) + 0.5)
            a = ((y[1] - y[2]) * (gx - x[2]) + (x[2] - x[1]) * (gy - y[2])) / den
            b = ((y[2] - y[0]) * (gx - x[2]) + (x[0] - x[2]) * (gy - y[2])) / den
            c = 1 - a - b
            inside = (a >= 0) & (b >= 0) & (c >= 0)
            if not inside.any():
                continue
            d = a * zc[t[0]] + b * zc[t[1]] + c * zc[t[2]]
            sub = zb[y0:y1 + 1, x0:x1 + 1]
            win = inside & (d < sub)
            if not win.any():
                continue
            sub[win] = d[win]
            colr = a[..., None] * col[t[0]] + b[..., None] * col[t[1]] + c[..., None] * col[t[2]]
            img[y0:y1 + 1, x0:x1 + 1][win] = colr[win]
        if yaw == 0:  # the screen, a grey picture
            s = layout
            cs = [(-s.SCREEN_WIDTH / 2, s.SCREEN_HEIGHT / 2), (s.SCREEN_WIDTH / 2, -s.SCREEN_HEIGHT / 2)]
            x0, x1 = W / 2 + cs[0][0] / s.SCREEN_DIST * F, W / 2 + cs[1][0] / s.SCREEN_DIST * F
            y0, y1 = H / 2 - cs[0][1] / s.SCREEN_DIST * F, H / 2 - cs[1][1] / s.SCREEN_DIST * F
            img[int(y0):int(y1), int(x0):int(x1)] = (0.45, 0.5, 0.6)
        Image.fromarray((np.clip(img, 0, 1) * 255).astype(np.uint8)).save("%s_%s.png" % (prefix, name))


def main():
    argv = sys.argv[1:]
    opt = lambda k, d: type(d)(argv[argv.index(k) + 1]) if k in argv else d
    skip = {i + 1 for i, a in enumerate(argv) if a in ("--preview", "--rays", "--bounces")}
    args = [a for i, a in enumerate(argv) if not a.startswith("--") and i not in skip]
    root = args[0] if args else "3dmodels"
    out = args[1] if len(args) > 1 else os.path.join(os.path.dirname(__file__), "..", "..", "src", "runtime", "gpu", "room.bin")
    textures, white, mesh, outside = build(root)
    p, n, uv, bits, tex, alb, tris, clear = subdivide(*mesh.done(), EDGE)
    print("%d vertices, %d triangles to bake" % (len(p), len(tris)))
    e = bake(p, n, alb, tris, clear, opt("--rays", 768), opt("--bounces", 3))
    e = smooth(e, p, n, tris)
    lit = encode_lit(e)
    if outside.count:  # models outside the window: not baked, a flat moonlight, in the bake's vertex format
        op, on, ouv, obits, otex, oalb, otris, _ = outside.done()
        e = np.concatenate([e, np.tile((0.05, 0.07, 0.14, 0.0), (len(op), 1))])
        lit = np.concatenate([lit, encode_lit(e[len(p):])])
        tris = np.concatenate([tris, otris + len(p)])
        p, n, uv, bits, tex, alb = [np.concatenate(a) for a in ((p, op), (n, on), (uv, ouv), (bits, obits), (tex, otex), (alb, oalb))]
    verts, groups = write(out, textures, white, p, n, uv, bits, tex, tris, lit)
    print("%d textures, %d groups, %d vertices, %d triangles, %.2f MB" % (len(textures), len(groups), len(verts), len(tris),
                                                                     os.path.getsize(out) / 1e6))
    if "--preview" in argv:
        preview(argv[argv.index("--preview") + 1], textures, verts, tris, alb, np.asarray(e), tex, bits)


main()
