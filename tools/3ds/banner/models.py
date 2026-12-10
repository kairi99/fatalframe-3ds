"""Original 3D models for the banner (task 7.30), made in code: an antique box camera (own design), a paper lantern, paper talismans, and
the title letters as stacked alpha-cut slices of a text texture. Nothing here copies a game asset. Meshes are flat shaded triangle soups."""
import math
import numpy as np
from PIL import Image, ImageDraw, ImageFilter

class Mat:
    def __init__(self, name, color=(1, 1, 1, 1), tex=None, mode="OPAQUE", ambient=0.35, double=False, emission=(0, 0, 0)):
        self.name, self.color, self.tex, self.mode, self.ambient, self.double, self.emission = name, color, tex, mode, ambient, double, emission

class Prim:
    def __init__(self, mat):
        self.mat, self.tris = mat, []          # tris: list of (3 positions, 3 uvs)
    def add(self, p, uv=None):
        self.tris.append((np.array(p, np.float32), np.array(uv if uv is not None else [[0, 0]] * 3, np.float32)))
    def quad(self, a, b, c, d, uv=((0, 1), (1, 1), (1, 0), (0, 0))):
        self.add([a, b, c], [uv[0], uv[1], uv[2]]); self.add([a, c, d], [uv[0], uv[2], uv[3]])
    def arrays(self):
        P = np.array([t[0] for t in self.tris], np.float32)           # (T,3,3)
        U = np.array([t[1] for t in self.tris], np.float32)
        n = np.cross(P[:, 1] - P[:, 0], P[:, 2] - P[:, 0])
        n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-9)
        return P, np.repeat(n[:, None, :], 3, 1), U

def box(pr, c, s, R=None):
    """axis-aligned box at c with size s, optionally rotated by matrix R about c; outward CCW faces"""
    x, y, z = (np.array(s) / 2).tolist()
    v = np.array([[-x, -y, -z], [x, -y, -z], [x, y, -z], [-x, y, -z], [-x, -y, z], [x, -y, z], [x, y, z], [-x, y, z]], np.float32)
    if R is not None: v = v @ np.array(R, np.float32).T
    v = v + np.array(c, np.float32)
    for f in ((4, 5, 6, 7), (1, 0, 3, 2), (5, 1, 2, 6), (0, 4, 7, 3), (7, 6, 2, 3), (0, 1, 5, 4)):
        pr.quad(v[f[0]], v[f[1]], v[f[2]], v[f[3]])

def frustum(pr, z0, z1, r0, r1, segs=16, cap=False, sq=False):
    """tube along z from z0 (radius r0) to z1 (radius r1); sq = square section"""
    ring = lambda r, z: [(r * (math.cos(a) if not sq else max(-1, min(1, math.cos(a) * 1.4142))), r * (math.sin(a) if not sq else max(-1, min(1, math.sin(a) * 1.4142))), z)
                         for a in (2 * math.pi * i / segs for i in range(segs))]
    a, b = ring(r0, z0), ring(r1, z1)
    for i in range(segs):
        j = (i + 1) % segs
        pr.quad(a[i], a[j], b[j], b[i])
    if cap:
        for r, z, f in ((r1, z1, 1), (r0, z0, -1)):
            rr = ring(r, z)
            for i in range(segs):
                j = (i + 1) % segs
                tri = [(0, 0, z), rr[i], rr[j]] if f > 0 else [(0, 0, z), rr[j], rr[i]]
                pr.add(tri)

def rotx(a): c, s = math.cos(a), math.sin(a); return [[1, 0, 0], [0, c, -s], [0, s, c]]
def rotz(a): c, s = math.cos(a), math.sin(a); return [[c, -s, 0], [s, c, 0], [0, 0, 1]]

def camera_model():
    """antique bellows camera on its back, lens toward +z. Returns list of Prim. Size about 7 x 7 x 9 units."""
    wood, brass, dark, glass, leather = (Mat("m3_wood", (0.45, 0.27, 0.13, 1)), Mat("m3_brass", (0.85, 0.62, 0.22, 1)), Mat("m3_dark", (0.12, 0.1, 0.09, 1)),
                                        Mat("m3_glass", (0.35, 0.5, 0.6, 1), ambient=0.6), Mat("m3_leather", (0.2, 0.12, 0.1, 1)))
    pw, pb, pd, pg, pl = Prim(wood), Prim(brass), Prim(dark), Prim(glass), Prim(leather)
    box(pw, (0, 0, -2.2), (5.2, 4.6, 3.4))                          # body
    box(pb, (0, 2.45, -2.2), (5.4, 0.3, 3.6)); box(pb, (0, -2.45, -2.2), (5.4, 0.3, 3.6))   # brass rails
    box(pd, (0, 0, -3.95), (4.2, 3.8, 0.12))                        # ground-glass back
    box(pw, (0, 3.0, -2.6), (1.6, 0.9, 1.4)); box(pb, (0, 3.6, -2.6), (1.2, 0.22, 1.0))      # viewfinder
    for k in range(7):                                              # bellows: pleated square frustums
        z0 = -0.5 + k * 0.62
        r0 = 2.2 - k * 0.13; r1 = 2.2 - (k + 0.5) * 0.13
        frustum(pl, z0, z0 + 0.31, r0, r1 * 1.12, 4, sq=True); frustum(pl, z0 + 0.31, z0 + 0.62, r1 * 1.12, 2.2 - (k + 1) * 0.13, 4, sq=True)
    box(pw, (0, 0, 4.0), (2.6, 2.6, 0.35))                         # lens board
    frustum(pb, 4.15, 5.6, 0.95, 0.95, 20, cap=False); frustum(pb, 5.6, 5.75, 0.95, 0.7, 20, cap=True)   # barrel and rim
    for i in range(20):                                             # lens glass disc
        a, b = 2 * math.pi * i / 20, 2 * math.pi * (i + 1) / 20
        pg.add([(0, 0, 5.62), (0.62 * math.cos(a), 0.62 * math.sin(a), 5.62), (0.62 * math.cos(b), 0.62 * math.sin(b), 5.62)])
    for sgn in (-1, 1):                                             # two tripod legs seen under the body, third behind
        box(pw, (sgn * 1.3, -3.9, -2.2), (0.35, 3.2, 0.35), rotz(sgn * 0.2))
    box(pw, (0, -3.9, -4.4), (0.35, 3.2, 0.35), rotx(-0.25))
    box(pb, (2.8, 0.2, -2.2), (0.4, 0.4, 0.4))                      # focusing knob
    return [p for p in (pw, pb, pd, pg, pl) if p.tris]

def lantern_model():
    """hanging paper lantern: wooden frame, glowing core, roof. About 3 x 7 x 3."""
    wood, paper, glow, brass = Mat("m3_lwood", (0.2, 0.12, 0.08, 1)), Mat("m3_paper", (0.9, 0.75, 0.5, 1), ambient=0.55), \
        Mat("m3_flame", (0.6, 0.4, 0.1, 1), ambient=0.0, emission=(0.9, 0.6, 0.2)), Mat("m3_lbrass", (0.7, 0.5, 0.2, 1))
    pw, pp, pg, pb = Prim(wood), Prim(paper), Prim(glow), Prim(brass)
    for sx in (-1, 1):
        for sz in (-1, 1):
            box(pw, (sx * 1.3, 0, sz * 1.3), (0.28, 4.0, 0.28))
    box(pw, (0, -2.1, 0), (3.2, 0.3, 3.2))
    for sgn in (-1, 1):
        box(pp, (sgn * 1.3, 0, 0), (0.05, 3.6, 2.4)); box(pp, (0, 0, sgn * 1.3), (2.4, 3.6, 0.05))
    box(pg, (0, -0.4, 0), (0.7, 1.2, 0.7))
    for i, s in enumerate((3.6, 2.8, 2.0, 1.2)):                    # stepped roof
        box(pw, (0, 2.2 + i * 0.35, 0), (s, 0.35, s))
    box(pb, (0, 3.9, 0), (0.3, 0.8, 0.3)); box(pb, (0, 4.5, 0), (0.12, 1.2, 0.12))
    return [p for p in (pw, pp, pg, pb) if p.tris]

def talisman_tex():
    """paper strip with ink strokes (own drawing, not a game asset)"""
    S = 2
    im = Image.new("RGBA", (64 * S, 128 * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rectangle((2 * S, 0, 62 * S, 128 * S), fill=(226, 208, 160, 255))
    d.rectangle((2 * S, 0, 62 * S, 5 * S), fill=(150, 110, 70, 255)); d.rectangle((2 * S, 123 * S, 62 * S, 128 * S), fill=(150, 110, 70, 255))
    rng = np.random.RandomState(4)
    ink = (170, 30, 30, 255)
    for k in range(5):
        y = (16 + k * 20) * S
        pts = [(32 * S + int(rng.randint(-14, 14)) * S, y + j * 4 * S) for j in range(5)]
        d.line(pts, fill=ink, width=3 * S)
        d.line([(14 * S, y + 2 * S), (50 * S, y + int(rng.randint(-3, 3)) * S)], fill=ink, width=2 * S)
    im = im.filter(ImageFilter.GaussianBlur(0.6)).resize((64, 128), Image.LANCZOS)
    return im

def talisman_model(tex="talisman"):
    p = Prim(Mat("m3_talisman", (1, 1, 1, 1), tex=tex, mode="MASK", ambient=0.55, double=True))
    p.quad((-1.1, -2.6, 0), (1.1, -2.6, 0), (1.1, 2.6, 0), (-1.1, 2.6, 0))
    return [p]

def title_slices(tex="logo", n=5, depth=0.8, w=33.0, h=16.5):
    """stacked alpha-cut copies of the logo texture: front copy full colour, deeper copies darker (thickness)"""
    out = []
    for i in range(n):
        k = i / (n - 1)
        shade = 1.0 if i == 0 else 0.55 - 0.35 * k
        p = Prim(Mat("m3_logo%d" % i, (shade, shade, shade, 1), tex=tex, mode="MASK", ambient=0.0))
        z = -k * depth
        p.quad((-w / 2, -h / 2, z), (w / 2, -h / 2, z), (w / 2, h / 2, z), (-w / 2, h / 2, z))
        out.append(p)
    return out
