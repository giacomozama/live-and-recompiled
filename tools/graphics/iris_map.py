#!/usr/bin/env python3
"""The procedural eyes' iris structure (src/conker/common/lighting.cpp kEyePs), built offline in layers the way an
ocularist paints one (after Lefohn et al., "An Ocularist's Approach to Human Iris Synthesis", IEEE CG&A 2003).

The map is polar: x round the iris (wrapping), y across it from the pupil's edge (0) to the limbus (1). Each texel is
a tone over the game's own iris colors, 1 leaving them as they are: the structure is light and shade, the hue stays
the character's. Layers, back to front:
  - the stroma's ground, a faint mottle;
  - crypts: pits in the anterior layer with defined edges, darker (the deeper layer showing, its own strands dim on
    their floors), elongated along the fibers, most just outside the collarette, a few out toward the edge, each
    with a lighter rim of the tissue round it;
  - fiber bundles (trabeculae): smooth wandering curves from the collarette out to the edge, wider and fewer than
    the pupillary zone's, merging and parting, lighter than the ground; they part round the crypts;
  - the pupillary zone's fibers: short, fine, dense, straight;
  - the collarette: a jagged raised ring between the two zones, lighter;
  - contraction furrows: broken concentric arcs in the outer zone, darker;
  - the pupil's ruff: a dark beaded rim at the pupil's edge;
  - the limbus: darkening into the last tenth;
  - fine grain over all.

The game embeds it as src/conker/common/eye_iris.png, 8 bits a texel holding half the tone (0..2):

  tools/graphics/iris_map.py src/conker/common/eye_iris.png [--preview out.png] [--texture tex_XXXX.bmp] [--seed N]

(out.npy instead keeps the floats.)
"""

import argparse
import sys

import numpy as np

W, H = 4096, 1024  # round, across
SX, SY = W / 2048, H / 512  # sizes below are in texels of a 2048 x 512 map, scaled to this one


def smooth_noise_1d(rng, n, cells, periodic=True):
    """n samples of a smooth random curve with about `cells` bumps over its length (cubic interpolation)"""
    k = rng.standard_normal(cells + (0 if periodic else 3))
    x = np.arange(n) / n * cells
    i = np.floor(x).astype(int)
    f = x - i
    idx = lambda o: (i + o) % cells if periodic else np.clip(i + o, 0, cells + 2)
    p0, p1, p2, p3 = k[idx(-1)], k[idx(0)], k[idx(1)], k[idx(2)]
    return 0.5 * ((2 * p1) + (-p0 + p2) * f + (2 * p0 - 5 * p1 + 4 * p2 - p3) * f * f + (-p0 + 3 * p1 - 3 * p2 + p3) * f ** 3)


def blur(img, sx, sy):
    """gaussian blur, wrapping round (x), clamped across (y)"""
    out = img
    if sx > 0:
        r = int(3 * sx) + 1
        k = np.exp(-0.5 * (np.arange(-r, r + 1) / sx) ** 2)
        k /= k.sum()
        f = np.fft.rfft(out, axis=1)
        kk = np.zeros(out.shape[1])
        kk[: r + 1] = k[r:]
        kk[-r:] = k[:r]
        out = np.fft.irfft(f * np.fft.rfft(kk)[None, :], n=out.shape[1], axis=1)
    if sy > 0:
        r = int(3 * sy) + 1
        k = np.exp(-0.5 * (np.arange(-r, r + 1) / sy) ** 2)
        k /= k.sum()
        pad = np.pad(out, ((r, r), (0, 0)), mode="edge")
        out = sum(k[j] * pad[j : j + out.shape[0]] for j in range(2 * r + 1))
    return out


def grain(rng, scale_x, scale_y):
    return blur(rng.standard_normal((H, W)), scale_x, scale_y)


def splat_strands(acc, xs, ys, widths, amps):
    """adds soft strands: for each row y the strands' centers xs (texels, any), half widths and strengths"""
    cols = np.arange(W)
    for y in range(H):
        cx, w, a = xs[:, y], widths[:, y], amps[:, y]
        live = a != 0
        cx, w, a = cx[live], w[live], a[live]
        if not len(cx):
            continue
        reach = int(np.ceil(3 * w.max()))
        offs = np.arange(-reach, reach + 1)
        c0 = np.floor(cx).astype(int)
        px = c0[:, None] + offs[None, :]
        d = px - cx[:, None]
        # a sharp bright core in a softer body: a fiber's edge stays defined close up
        g = a[:, None] * (0.55 * np.exp(-0.5 * (d / (0.35 * w[:, None])) ** 2) + 0.45 * np.exp(-0.5 * (d / w[:, None]) ** 2))
        np.add.at(acc[y], px % W, g)
    return acc


def build(seed):
    rng = np.random.default_rng(seed)
    yy = (np.arange(H) + 0.5) / H  # 0 pupil edge, 1 limbus
    tone = np.zeros((H, W))

    # the collarette's place round the iris: jagged, about 0.3 across
    cpos = 0.3 + 0.035 * smooth_noise_1d(rng, W, 14) + 0.015 * smooth_noise_1d(rng, W, 57)
    cpos_t = cpos * H

    # ground mottle
    tone += 0.04 * grain(rng, 18 * SX, 10 * SY) / 0.05

    # crypts: elliptical pits (polar texels), elongated across (radially), darker, a lighter rim round them
    crypt = np.zeros((H, W))
    rim = np.zeros((H, W))
    yv = np.arange(H)[:, None]
    xv = np.arange(W)[None, :]
    n_crypts = 90
    for _ in range(n_crypts):
        x0 = rng.uniform(0, W)
        c_here = cpos_t[int(x0) % W]
        if rng.random() < 0.8:  # just outside the collarette
            y0 = c_here + rng.uniform(0.04, 0.22) * H
            rx, ry = rng.uniform(5, 15) * SX, rng.uniform(18, 55) * SY
        else:  # out toward the edge, smaller
            y0 = rng.uniform(0.62, 0.86) * H
            rx, ry = rng.uniform(3, 8) * SX, rng.uniform(8, 22) * SY
        dx = (xv - x0 + W / 2) % W - W / 2
        lean = rng.uniform(-0.25, 0.25) * SX / SY
        dxx = dx - lean * (yv - y0)
        q = np.sqrt((dxx / rx) ** 2 + ((yv - y0) / ry) ** 2)
        wob = 1 + 0.18 * np.sin(np.arctan2(yv - y0, dxx) * rng.integers(2, 5) + rng.uniform(0, 6.28))
        q = q / wob
        # a defined edge, deepest in the middle
        edge = np.clip((1.04 - q) / 0.08, 0, 1)
        edge = edge * edge * (3 - 2 * edge)
        crypt = np.maximum(crypt, edge * (0.6 + 0.4 * np.clip(1 - q * q, 0, 1)) * rng.uniform(0.6, 1.0))
        rim = np.maximum(rim, np.exp(-((q - 1.1) / 0.09) ** 2) * (q > 0.9))
    crypt = blur(crypt, 0.6 * SX, 0.6 * SY)
    rim = blur(rim, 0.6 * SX, 0.6 * SY)

    # fiber bundles of the outer (ciliary) zone: wandering curves from the collarette to the edge
    fib = np.zeros((H, W))
    n = 1600
    xs = np.zeros((n, H))
    widths = np.zeros((n, H))
    amps = np.zeros((n, H))
    for s in range(n):
        x0 = rng.uniform(0, W)
        wander = np.cumsum(rng.standard_normal(H)) * 0.0
        drift = (smooth_noise_1d(rng, H, 4, periodic=False) * rng.uniform(4, 14)
                 + smooth_noise_1d(rng, H, 11, periodic=False) * 2.5) * SX
        swirl = rng.uniform(-0.04, 0.04) * SX / SY * np.arange(H)
        xs[s] = x0 + drift + swirl + wander
        start = cpos_t[int(x0) % W] + rng.uniform(-6, 30) * SY
        end = H * rng.uniform(0.78, 1.02)
        along = np.clip((np.arange(H) - start) / max(end - start, 1), 0, 1)
        fade = np.sin(np.pi * along) ** 0.6 * ((np.arange(H) > start) & (np.arange(H) < end))
        widths[s] = rng.uniform(1.4, 3.0) * SX * (1 + 0.4 * along) * (1 + 0.25 * smooth_noise_1d(rng, H, 6, periodic=False))
        amps[s] = rng.uniform(0.06, 0.2) * fade
    splat_strands(fib, xs, np.arange(H), np.maximum(widths, 0.6 * SX), amps)
    # bundles part round the crypts
    fib *= 1 - 0.5 * np.clip(crypt * 1.5, 0, 1)
    fib = fib - 0.8 * blur(fib, 7 * SX, 3 * SY)  # the gaps between bundles in shade

    # the pupillary zone: short fine straight fibers, dense
    pz = np.zeros((H, W))
    n = 1800
    xs = np.zeros((n, H))
    widths = np.zeros((n, H))
    amps = np.zeros((n, H))
    for s in range(n):
        x0 = rng.uniform(0, W)
        xs[s] = x0 + smooth_noise_1d(rng, H, 3, periodic=False) * 1.5 * SX
        end = cpos_t[int(x0) % W] * rng.uniform(0.6, 1.05)
        r = np.arange(H)
        along = np.clip(r / max(end, 1), 0, 1)
        widths[s] = rng.uniform(1.1, 2.0) * SX
        amps[s] = rng.uniform(0.05, 0.12) * (r < end) * np.sin(np.pi * np.clip(along * 0.9 + 0.1, 0, 1)) ** 0.5
    splat_strands(pz, xs, np.arange(H), widths, amps)

    # collarette: a raised lighter ring, its own width wavering; inside it the pupillary zone a touch lighter
    dist = (np.arange(H)[:, None] - cpos_t[None, :]) / H
    cw = 0.018 * (1 + 0.4 * smooth_noise_1d(rng, W, 33))[None, :]
    collar = np.exp(-(dist / cw) ** 2)
    inner = 1 / (1 + np.exp(dist / 0.01))

    # contraction furrows: broken concentric arcs in the outer zone
    furrow = np.zeros((H, W))
    for _ in range(3):
        y0 = rng.uniform(0.62, 0.9) * H + smooth_noise_1d(rng, W, 9) * 4 * SY
        on = np.clip(smooth_noise_1d(rng, W, 7) * 1.5 + 0.2, 0, 1)
        furrow += np.exp(-((np.arange(H)[:, None] - y0[None, :]) / (5.0 * SY)) ** 2) * on[None, :] * rng.uniform(0.6, 1)

    # the pupil's ruff: dark, beaded
    beads = 0.7 + 0.3 * np.clip(smooth_noise_1d(rng, W, 220) * 0.8 + 0.5, 0, 1)
    ruff = np.exp(-((np.arange(H)[:, None]) / (0.035 * H)) ** 2) * beads[None, :]

    limbus = np.clip((yy - 0.86) / 0.14, 0, 1)[:, None] ** 1.5

    fine = grain(rng, 1.5 * SX, 1.25 * SY)
    fine /= fine.std()

    tone = 0.97 + tone
    tone += 1.6 * fib + 1.2 * (pz - 0.7 * blur(pz, 4 * SX, 2 * SY)) * (0.6 + 0.4 * inner)
    tone += 0.07 * inner
    tone += 0.14 * collar
    tone -= 0.34 * crypt
    # the deeper layer's own strands in the crypts' floors, dimmer and finer than the bundles over them
    deep = np.roll(fib, (int(37 * SY), int(611 * SX)), axis=(0, 1))
    tone += 2.2 * crypt * deep
    tone += 0.09 * rim * (1 - crypt)
    tone -= 0.06 * furrow
    tone -= 0.55 * ruff
    tone -= 0.45 * limbus
    tone += 0.015 * fine
    return np.clip(tone, 0.05, 1.8).astype(np.float32)


def preview(tone, path, tex_path=None):
    """the map unwrapped, and laid on an iris (Conker's colors from the game's texture when given) at a close-up's
    size and a play size"""
    from PIL import Image

    def iris_colors(ri):
        if tex_path:
            sys.path.insert(0, "/tmp")
            import struct

            d = open(tex_path, "rb").read()
            off = struct.unpack("<I", d[10:14])[0]
            w, h = struct.unpack("<ii", d[18:26])
            a = np.frombuffer(d[off : off + abs(w * h) * 4], np.uint8).reshape(abs(h), w, 4)
            if h > 0:
                a = a[::-1]
            a = a[..., [2, 1, 0]].astype(float) / 255
            C, R = np.array([0.508, 0.492]), np.array([0.219, 0.344])
            out = []
            for t in np.linspace(0.52, 0.95, 64):
                cols = []
                for ang in np.linspace(0, 2 * np.pi, 64, endpoint=False):
                    u, v = C + np.array([np.cos(ang), np.sin(ang)]) * R * t
                    cols.append(a[int(v * h) % h, int(u * w) % w])
                out.append(np.mean(cols, 0))
            prof = np.array(out)
            return np.stack([np.interp(ri, np.linspace(0, 1, 64), prof[:, c]) for c in range(3)], -1)
        inner, outer = np.array([0.5, 0.7, 0.85]), np.array([0.07, 0.27, 0.75])
        return inner + (outer - inner) * ri[..., None]

    def render(n):
        v, u = (np.mgrid[0:n, 0:n] + 0.5) / n * 2.3 - 1.15
        r = np.hypot(u, v)
        ang = (np.arctan2(v, u) / (2 * np.pi)) % 1
        pr = 0.45
        ri = np.clip((r - pr) / (1 - pr), 0, 1)
        # sample the map with a box over the pixel's footprint (its mips, roughly)
        step = max(1, int(round((2.3 / n) / (1 - pr) * H / 1.5)))
        t = tone
        if step > 1:
            t = blur(tone, step * 2, step * 0.8)
        # bilinear, as the GPU samples it
        fx, fy = ang * W - 0.5, np.clip(ri * H - 0.5, 0, H - 1.001)
        x0, y0 = np.floor(fx).astype(int), np.floor(fy).astype(int)
        ax, ay = fx - x0, fy - y0
        g = lambda yy, xx: t[yy, xx % W]
        tt = (g(y0, x0) * (1 - ax) + g(y0, x0 + 1) * ax) * (1 - ay) + (g(y0 + 1, x0) * (1 - ax) + g(y0 + 1, x0 + 1) * ax) * ay
        col = iris_colors(ri) * tt[..., None]
        aa = 2.3 / n
        im = np.clip((1 + aa - r) / (2 * aa), 0, 1)[..., None]
        pm = np.clip((pr + aa - r) / (2 * aa), 0, 1)[..., None]
        out = np.array([0.97, 0.97, 0.98]) * (1 - im) + im * (col * (1 - pm) + 0.03 * pm)
        return Image.fromarray((np.clip(out, 0, 1) * 255).astype(np.uint8))

    big = render(900)
    zoom = render(3600).crop((2300, 700, 2900, 1300))  # an iris some 3000 px across, a corner of it
    small = render(48).resize((300, 300), Image.NEAREST)
    unwrapped = Image.fromarray((np.clip(tone / 1.6, 0, 1) * 255).astype(np.uint8)).resize((1200, 300))
    sheet = Image.new("RGB", (1530, 900 + 320), (30, 30, 30))
    sheet.paste(big, (0, 0))
    sheet.paste(small, (910, 0))
    sheet.paste(unwrapped.convert("RGB"), (10, 910))
    sheet.paste(zoom, (910, 310))
    sheet.save(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--preview")
    ap.add_argument("--texture", help="the game's iris texture as a capture's tex_*.bmp, for the preview's colors")
    ap.add_argument("--seed", type=int, default=7)
    a = ap.parse_args()
    tone = build(a.seed)
    if a.out.endswith(".png"):
        from PIL import Image

        Image.fromarray(np.clip(np.round(tone / 2 * 255), 0, 255).astype(np.uint8), "L").save(a.out, optimize=True)
    else:
        np.save(a.out, tone)
    if a.preview:
        preview(tone, a.preview, a.texture)


if __name__ == "__main__":
    main()
