"""Banner scene (task 7.30): 3D objects around the title, a looping animation, a glTF writer (input of pycgfx) and a small z-buffer software
renderer that draws the same scene for the owner's preview (left and right eye).

World units: the HOME menu's banner camera (pycgfx's banner-camera.gltf) sits at (0, 1, 44.786) looking down -Z, vertical FOV 30 degrees,
aspect 5:3 (400x240), so the plane z = 0 spans x -20..20, y -11..13 and is the screen plane (zero parallax). z < 0 is behind the screen,
z > 0 in front (the near plane is 26.5 from the eye: nothing may be nearer than z = 18)."""
import json, math, struct, io
import numpy as np
from PIL import Image

import models
from models import Mat, Prim

CAMZ = 44.786
CAM = np.array([0.0, 1.0, CAMZ])
VIEW_W, VIEW_H = 40.0, 24.0
LOOP, KEY_DT = 8.0, 0.25

def _sin(t, period, phase=0.0):
    return math.sin(2 * math.pi * (t / period) + phase)

class Obj:
    def __init__(self, name, prims, pos, euler=(0, 0, 0), anim=None, pivot=(0, 0, 0)):
        self.name, self.prims, self.pos, self.euler, self.anim, self.pivot = name, prims, np.array(pos, float), euler, anim, np.array(pivot, float)   # euler = (roll z, yaw y, pitch x) degrees
    def pose(self, t):
        d = self.anim(t) if self.anim else (0, 0, 0, 0, 0, 0)
        e = self.euler
        return self.pos + np.array(d[:3]), (e[0] + d[3], e[1] + d[4], e[2] + d[5])

def sprite(name, tex, w, h, z, mode, c=(0, 0, 0), ambient=0.0):
    p = Prim(Mat("mt_" + name, (1, 1, 1, 1), tex=tex, mode=mode, ambient=ambient))
    p.quad((-w / 2, -h / 2, 0), (w / 2, -h / 2, 0), (w / 2, h / 2, 0), (-w / 2, h / 2, 0))
    return p

def build_scene():
    # The HOME Menu turns every banner model about the vertical axis (pycgfx's demo captures show it for models without any animation); a logo
    # stays readable only with a billboard bone, as in bannertool's own banner (bone at (0, 1, 0), billboard mode 5 = YAxial; set in make_banner.py).
    # So: on the turn axis (x = z = 0), no rotation, a slow float only. Both node channels stay: a skeletal animation without members froze HOME.
    return [Obj("logo", models.title_slices(), (0.0, 1.0, 0.0), (0, 0, 0),
                anim=lambda t: (0, 0.35 * _sin(t, 4, 0.4), 0, 0, 0, 0))]

SCENE = build_scene()

def flame(t):
    """faint glow pulse of the front copy (diffuse colour factor)"""
    return 0.9 + 0.1 * _sin(t, 4, 1.0)

def rot_zyx(roll, yaw, pitch):
    """R = Rz(roll) Ry(yaw) Rx(pitch), degrees (the order of pycgfx's quaternion -> Euler conversion)"""
    cz, sz = math.cos(math.radians(roll)), math.sin(math.radians(roll))
    cy, sy = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
    cx, sx = math.cos(math.radians(pitch)), math.sin(math.radians(pitch))
    return np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]]) @ np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]]) @ np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])

def quat_zyx(roll, yaw, pitch):
    def q(ax, a):
        h = math.radians(a) / 2
        v = [0, 0, 0]; v[ax] = math.sin(h)
        return (v[0], v[1], v[2], math.cos(h))
    def mul(a, b):
        x1, y1, z1, w1 = a; x2, y2, z2, w2 = b
        return (w1 * x2 + x1 * w2 + y1 * z2 - z1 * y2, w1 * y2 - x1 * z2 + y1 * w2 + z1 * x2, w1 * z2 + x1 * y2 - y1 * x2 + z1 * w2, w1 * w2 - x1 * x2 - y1 * y2 - z1 * z2)
    return mul(mul(q(2, roll), q(1, yaw)), q(0, pitch))

def all_mats():
    seen = {}
    for o in SCENE:
        for p in o.prims:
            seen.setdefault(p.mat.name, p.mat)
    return list(seen.values())

# ---------------- glTF ----------------
def build_glb(layers):
    """layers: {texture name: PIL image (RGB for opaque, RGBA otherwise)} -> glb bytes: one node and mesh per object, one primitive per material"""
    chunks, views, accs = bytearray(), [], []
    def add(data, target=None):
        while len(chunks) % 4: chunks.append(0)
        views.append({"buffer": 0, "byteOffset": len(chunks), "byteLength": len(data), **({"target": target} if target else {})})
        chunks.extend(data)
        return len(views) - 1
    def acc(view, ctype, count, typ, **kw):
        accs.append({"bufferView": view, "componentType": ctype, "count": count, "type": typ, **kw})
        return len(accs) - 1
    mats, midx, texs, imgs, tidx = [], {}, [], [], {}
    for m in all_mats():
        pbr = {"baseColorFactor": list(m.color), "metallicFactor": 0, "roughnessFactor": 1}
        if m.tex:
            if m.tex not in tidx:
                buf = io.BytesIO(); layers[m.tex].save(buf, "PNG")
                imgs.append({"name": "tex_" + m.tex, "mimeType": "image/png", "bufferView": add(buf.getvalue())})
                texs.append({"source": len(imgs) - 1, "sampler": 0}); tidx[m.tex] = len(texs) - 1
            pbr["baseColorTexture"] = {"index": tidx[m.tex]}
        mats.append({"name": m.name, "alphaMode": m.mode, "doubleSided": m.double, "pbrMetallicRoughness": pbr, **({"alphaCutoff": 0.5} if m.mode == "MASK" else {})})
        midx[m.name] = len(mats) - 1
    meshes, nodes = [], []
    for o in SCENE:
        prims = []
        for p in o.prims:
            P, N, U = p.arrays()
            P = (P - o.pivot.astype(np.float32)).reshape(-1, 3); N = N.reshape(-1, 3); U = U.reshape(-1, 2) * np.array([1, 1], np.float32)
            n = len(P)
            ap = acc(add(P.astype(np.float32).tobytes(), 34962), 5126, n, "VEC3", min=P.min(0).tolist(), max=P.max(0).tolist())
            an = acc(add(N.astype(np.float32).tobytes(), 34962), 5126, n, "VEC3")
            au = acc(add(U.astype(np.float32).tobytes(), 34962), 5126, n, "VEC2")
            ai = acc(add(np.arange(n, dtype=np.uint16).tobytes(), 34963), 5123, n, "SCALAR")
            prims.append({"attributes": {"POSITION": ap, "NORMAL": an, "TEXCOORD_0": au}, "indices": ai, "material": midx[p.mat.name]})
        meshes.append({"name": o.name, "primitives": prims})
        p0, e = o.pose(0.0)
        nodes.append({"name": o.name, "mesh": len(meshes) - 1, "translation": [float(x) for x in p0], "rotation": [float(x) for x in quat_zyx(*e)]})
    times = [round(k * KEY_DT, 4) for k in range(int(LOOP / KEY_DT) + 1)]
    ta = acc(add(np.array(times, np.float32).tobytes()), 5126, len(times), "SCALAR", min=[0.0], max=[times[-1]])
    samplers, channels = [], []
    for i, o in enumerate(SCENE):
        tr = np.array([o.pose(t)[0] for t in times], np.float32)
        rq = np.array([quat_zyx(*o.pose(t)[1]) for t in times], np.float32)
        for path, data, typ in (("translation", tr, "VEC3"), ("rotation", rq, "VEC4")):
            samplers.append({"input": ta, "output": acc(add(data.tobytes()), 5126, len(times), typ), "interpolation": "LINEAR"})
            channels.append({"sampler": len(samplers) - 1, "target": {"node": i, "path": path}})
    fm = midx["m3_logo0"]
    fl = np.array([[flame(t), flame(t), flame(t), 1.0] for t in times], np.float32)
    samplers.append({"input": ta, "output": acc(add(fl.tobytes()), 5126, len(times), "VEC4"), "interpolation": "LINEAR"})
    channels.append({"sampler": len(samplers) - 1, "target": {"path": "pointer", "extensions": {"KHR_animation_pointer": {"pointer": "/materials/%d/pbrMetallicRoughness/baseColorFactor" % fm}}}})
    doc = {"asset": {"version": "2.0", "generator": "zero3ds make_banner.py"}, "extensionsUsed": ["KHR_animation_pointer"],
           "scene": 0, "scenes": [{"nodes": list(range(len(nodes)))}], "nodes": nodes, "meshes": meshes, "materials": mats, "textures": texs, "images": imgs,
           "samplers": [{"magFilter": 9729, "minFilter": 9729, "wrapS": 33071, "wrapT": 33071}],
           "accessors": accs, "bufferViews": views, "buffers": [{"byteLength": len(chunks)}],
           "animations": [{"name": "loop", "samplers": samplers, "channels": channels}]}
    js = json.dumps(doc, separators=(",", ":")).encode()
    js += b" " * (-len(js) % 4)
    while len(chunks) % 4: chunks.append(0)
    return struct.pack("<4sII", b"glTF", 2, 12 + 8 + len(js) + 8 + len(chunks)) + struct.pack("<I4s", len(js), b"JSON") + js + struct.pack("<I4s", len(chunks), b"BIN\0") + bytes(chunks)

def stats():
    tris = sum(len(p.tris) * (2 if p.mat.double else 1) for o in SCENE for p in o.prims)
    return {"objects": len(SCENE), "primitives": sum(len(o.prims) for o in SCENE), "triangles": tris}

# ---------------- preview renderer ----------------
def _tex(layers, name, cache={}):
    if (name, id(layers)) not in cache:
        cache[(name, id(layers))] = np.asarray(layers[name].convert("RGBA"), np.float32) / 255
    return cache[(name, id(layers))]

def render_eye(layers, t, eye_dx, ss=2, objs=None, bg=(0, 0, 0), raw=False):
    """one eye at time t: eye shifted by eye_dx along x, off-axis so that the plane z = 0 does not move. Returns RGB 400x240."""
    W, H = 400 * ss, 240 * ss
    E = np.array([eye_dx, CAM[1], CAMZ])
    color = np.zeros((H, W, 3), np.float32) + np.array(bg, np.float32)
    zbuf = np.full((H, W), 1e9, np.float32)
    fl = flame(t)
    blended = []
    def tri(P, N, U, m, blend, color=color):
        w = CAMZ - P[:, 2]
        if (w < 26.5).any(): return
        sx = E[0] + (P[:, 0] - E[0]) * CAMZ / w
        sy = E[1] + (P[:, 1] - E[1]) * CAMZ / w
        px = (sx / VIEW_W + 0.5) * W - 0.5
        py = (0.5 - (sy - 1) / VIEW_H) * H - 0.5
        x0, x1 = max(0, int(math.floor(px.min()))), min(W - 1, int(math.ceil(px.max())))
        y0, y1 = max(0, int(math.floor(py.min()))), min(H - 1, int(math.ceil(py.max())))
        if x1 < x0 or y1 < y0: return
        d = (py[1] - py[2]) * (px[0] - px[2]) + (px[2] - px[1]) * (py[0] - py[2])
        if abs(d) < 1e-9: return
        if not m.double and d > 0: return          # back face (screen y points down: CCW in world = negative here)
        X, Y = np.meshgrid(np.arange(x0, x1 + 1), np.arange(y0, y1 + 1))
        l0 = ((py[1] - py[2]) * (X - px[2]) + (px[2] - px[1]) * (Y - py[2])) / d
        l1 = ((py[2] - py[0]) * (X - px[2]) + (px[0] - px[2]) * (Y - py[2])) / d
        l2 = 1 - l0 - l1
        ok = (l0 >= -1e-4) & (l1 >= -1e-4) & (l2 >= -1e-4)
        if not ok.any(): return
        iw = l0 / w[0] + l1 / w[1] + l2 / w[2]
        wz = 1 / iw
        zb = zbuf[y0:y1 + 1, x0:x1 + 1]
        ok &= wz < zb
        if not ok.any(): return
        u = (l0 * U[0][0] / w[0] + l1 * U[1][0] / w[1] + l2 * U[2][0] / w[2]) * wz
        v = (l0 * U[0][1] / w[0] + l1 * U[1][1] / w[1] + l2 * U[2][1] / w[2]) * wz
        base = np.array(m.color[:3], np.float32)
        if m.name == "m3_logo0": base = base * fl
        a = np.ones_like(u)
        rgb = np.broadcast_to(base, u.shape + (3,)).copy()
        if m.tex:
            tx = _tex(layers, m.tex); th, tw = tx.shape[:2]
            s = tx[np.clip((v * th).astype(int), 0, th - 1), np.clip((u * tw).astype(int), 0, tw - 1)]
            rgb *= s[..., :3]; a = s[..., 3]
        if m.mode == "MASK": ok &= a >= 0.5; a = np.ones_like(a)
        n = N[0]
        nl = abs(n[2]) if m.double else max(0.0, n[2])
        rgb = rgb * (m.ambient + nl) + np.array(m.emission, np.float32)
        sub = color[y0:y1 + 1, x0:x1 + 1]
        if blend:
            al = (a * ok)[..., None]; sub[:] = sub * (1 - al) + rgb * al
        else:
            sub[ok] = rgb[ok]; zb[ok] = wz[ok]
    for o in (objs if objs is not None else SCENE):
        pos, e = o.pose(t)
        R = rot_zyx(*e)
        for p in o.prims:
            P, N, U_ = p.arrays()
            Pw = (P.reshape(-1, 3) - o.pivot) @ R.T + pos
            Nw = N.reshape(-1, 3) @ R.T
            Pw, Nw = Pw.reshape(-1, 3, 3), Nw.reshape(-1, 3, 3)
            for k in range(len(Pw)):
                U = U_[k]
                if p.mat.mode == "BLEND": blended.append((float(Pw[k][:, 2].mean()), Pw[k], Nw[k], U, p.mat))
                else: tri(Pw[k], Nw[k], U, p.mat, False)
    for _, P, N, U, m in sorted(blended, key=lambda b: b[0]):
        tri(P, N, U, m, True)
    im = Image.fromarray((np.clip(color, 0, 1) * 255).astype(np.uint8))
    return im if raw or ss == 1 else im.resize((400, 240), Image.LANCZOS)

