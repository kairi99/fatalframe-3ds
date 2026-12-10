"""Read-only access to the disc's IMG_HD.BIN / IMG_BD.BIN (8-byte index entries: start sector (2048 B), size) and TIM2 decoding."""
import os, struct
import numpy as np

class Disc:
    def __init__(self, d):
        self.d = d
        hd = open(os.path.join(d, "IMG_HD.BIN"), "rb").read()
        self.ents = [struct.unpack_from("<II", hd, i * 8) for i in range(len(hd) // 8)]
        self.bd = open(os.path.join(d, "IMG_BD.BIN"), "rb")

    def file(self, i):
        s, sz = self.ents[i]
        self.bd.seek(s * 0x800)
        return self.bd.read(sz)

def tim2_at(b, p):
    """Decode the first picture of the TIM2 at b[p:] -> (H, W, 4) uint8 RGBA (alpha 0..255), or None."""
    if b[p:p + 4] != b"TIM2" or b[p + 4] not in (3, 4):
        return None
    base = p + 16
    tot, clut_sz, img_sz, hs, cc, fmt, mip, ct, it, w, h = struct.unpack_from("<IIIHHBBBBHH", b, base)
    img = base + hs
    if it in (4, 5):
        n = w * h
        raw = np.frombuffer(b, np.uint8, img_sz, img)
        idx = np.empty(n, np.uint8)
        if it == 5:
            idx[:] = raw[:n]
        else:
            idx[0::2] = raw[: n // 2] & 15
            idx[1::2] = raw[: n // 2] >> 4
        co = img + img_sz
        pal = _pixels(b, co, cc, ct & 0x3F)
        if cc == 256 and not ct & 0x80:      # CSM1: entries 8..15 and 16..23 of each 32 are swapped
            i = np.arange(256)
            pal = pal[(i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1)]
        return pal[idx].reshape(h, w, 4)
    return _pixels(b, img, w * h, it).reshape(h, w, 4)

def _pixels(b, o, n, t):
    if t == 3:
        a = np.frombuffer(b, np.uint8, n * 4, o).reshape(n, 4).copy()
    elif t == 2:
        a = np.frombuffer(b, np.uint8, n * 3, o).reshape(n, 3)
        a = np.concatenate([a, np.full((n, 1), 128, np.uint8)], 1)
    elif t == 1:
        v = np.frombuffer(b, "<u2", n, o).astype(np.int32)
        a = np.stack([(v & 31) << 3, ((v >> 5) & 31) << 3, ((v >> 10) & 31) << 3, np.where(v >> 15, 128, 0)], 1).astype(np.uint8)
    else:
        raise ValueError("pixel type %d" % t)
    a = a.astype(np.int32)
    a[:, 3] = np.minimum(255, a[:, 3] * 2)   # GS alpha 0x80 = opaque
    return a.astype(np.uint8)

def all_tim2(b):
    p = 0
    while True:
        p = b.find(b"TIM2", p)
        if p < 0:
            return
        try:
            im = tim2_at(b, p)
        except Exception:
            im = None
        if im is not None:
            yield p, im
        p += 4
