"""Strict structure check of a CGFX (own reader written from the 3dbrew CGFX page and checked against a bannertool CGFX, which is the
shape the HOME menu accepts): header, DATA block, the 15 DICT tables, patricia-tree lookup of every name, object magics, every relative
pointer inside the file, NUL-terminated names, size fields. Does NOT render anything or interpret model/animation contents.
usage: uv run python check_cgfx.py FILE.cgfx | FILE.bnr (a CBMD: the LZ11 CGFX is unpacked first)"""
import struct, sys

DICTS = ["models", "textures", "luts", "materials", "shaders", "cameras", "lights", "fogs", "scenes", "skeletal_anims", "material_anims",
         "visibility_anims", "camera_anims", "light_anims", "emitters"]
MAGIC = {"models": b"CMDL", "textures": b"TXOB", "luts": b"LUTS", "cameras": b"CCAM", "lights": b"CFLT", "scenes": b"CENV",
         "skeletal_anims": b"CANM", "material_anims": b"CANM", "visibility_anims": b"CANM", "camera_anims": b"CANM", "light_anims": b"CANM"}

def lz11(d):
    n = d[1] | d[2] << 8 | d[3] << 16
    p, out = 4, bytearray()
    while len(out) < n:
        fl = d[p]; p += 1
        for i in range(8):
            if len(out) >= n:
                break
            if fl & (0x80 >> i):
                b, t = d[p], d[p] >> 4
                if t == 0: ln, disp, p = ((b & 15) << 4 | d[p + 1] >> 4) + 0x11, ((d[p + 1] & 15) << 8 | d[p + 2]) + 1, p + 3
                elif t == 1: ln, disp, p = ((b & 15) << 12 | d[p + 1] << 4 | d[p + 2] >> 4) + 0x111, ((d[p + 2] & 15) << 8 | d[p + 3]) + 1, p + 4
                else: ln, disp, p = t + 1, ((b & 15) << 8 | d[p + 1]) + 1, p + 2
                for _ in range(ln): out.append(out[-disp])
            else:
                out.append(d[p]); p += 1
    return bytes(out)

def unwrap(b):
    """CBMD -> the default CGFX (LZ11 unpacked); a bare CGFX stays"""
    if b[:4] == b"CBMD":
        off = struct.unpack_from("<I", b, 8)[0]
        nxt = [o for o in (struct.unpack_from("<I", b, 4 * k)[0] for k in range(3, 33)) if o > off]
        end = struct.unpack_from("<I", b, 0x84)[0] or len(b)
        return lz11(b[off:end])
    return b

def check(b):
    errs, info = [], {}
    u32 = lambda o: struct.unpack_from("<I", b, o)[0]
    def err(m): errs.append(m)
    def ptr(at):                                   # relative pointer stored at `at`; 0 = null
        r = u32(at)
        if r == 0: return 0
        t = (at + r) & 0xFFFFFFFF
        if not 0 <= t < len(b): err("pointer at 0x%x leaves the file (target 0x%x)" % (at, t)); return -1
        return t
    def cstr(t):
        e = b.find(b"\0", t)
        if e < 0: err("unterminated string at 0x%x" % t); return None
        return b[t:e]
    if b[:4] != b"CGFX": return ["no CGFX magic"], info
    bom, hsz, rev, fsz, nblk = struct.unpack_from("<HHIII", b, 4)
    if bom != 0xFEFF: err("byte order mark %#x" % bom)
    if hsz != 0x14: err("header size %#x" % hsz)
    if fsz != len(b): err("file size field %d != length %d" % (fsz, len(b)))
    if b[0x14:0x18] != b"DATA": err("no DATA block")
    dsz = u32(0x18)
    if 0x14 + dsz > len(b): err("DATA size leaves the file")
    if nblk == 2:
        im = 0x14 + dsz
        if b[im:im + 4] != b"IMAG": err("block 2 is not IMAG")
        elif im + u32(im + 4) != len(b): err("IMAG block does not end at the end of the file")
    info.update(revision=hex(rev), size=len(b), blocks=nblk)
    for i, name in enumerate(DICTS):
        at = 0x1C + 8 * i
        cnt = u32(at)
        t = ptr(at + 4)
        if cnt == 0:
            if t: err("%s: count 0 but pointer set" % name)
            continue
        if t <= 0 or b[t:t + 4] != b"DICT": err("%s: no DICT at the pointer" % name); continue
        n = u32(t + 8)
        if n != cnt: err("%s: dict count %d != header count %d" % (name, n, cnt))
        if u32(t + 4) < 12 + 16 * (n + 1): err("%s: DICT size too small" % name)
        nodes = []
        for k in range(n + 1):
            o = t + 12 + 16 * k
            ref, left, right = struct.unpack_from("<IHH", b, o)
            nm, dt = ptr(o + 8), ptr(o + 12)
            nodes.append((ref, left, right, nm, dt))
        if nodes[0][0] != 0xFFFFFFFF: err("%s: root reference bit %#x" % (name, nodes[0][0]))
        names = []
        for k, (ref, left, right, nm, dt) in enumerate(nodes[1:], 1):
            if left > n or right > n: err("%s: node %d has a child index beyond the table" % (name, k)); continue
            s = cstr(nm) if nm > 0 else None
            if s is None: err("%s: node %d has no name" % (name, k)); continue
            names.append(s.decode("latin1"))
            if dt > 0:
                mg = MAGIC.get(name)
                at_ = dt if mg == b"CANM" else dt + 4          # animations start with the magic, other objects with a type word
                if mg and b[at_:at_ + 4] != mg: err("%s/%s: object magic %r, wanted %r" % (name, s.decode(), b[at_:at_ + 4], mg))
            elif name != "unknown": err("%s/%s: no data pointer" % (name, s.decode()))
        def find(key):
            node = nodes[0]
            while True:
                prev = node
                bit = (key[prev[0] >> 3] >> (prev[0] & 7)) & 1 if prev[0] != 0xFFFFFFFF and (prev[0] >> 3) < len(key) else 0
                node = nodes[prev[2] if bit else prev[1]]
                if prev[0] <= node[0] and prev[0] != 0xFFFFFFFF: return node
                if prev[0] == 0xFFFFFFFF and node[0] == 0xFFFFFFFF: return node
        for nm_ in names:
            key = nm_.encode("latin1")
            hit = find(key)
            hs = cstr(hit[3]) if hit[3] > 0 else None
            if hs != key: err("%s: patricia lookup of %r found %r" % (name, nm_, hs))
        info[name] = names
    return errs, info

if __name__ == "__main__":
    d = open(sys.argv[1], "rb").read()
    e, info = check(unwrap(d))
    for k, v in info.items(): print("%-16s %s" % (k, v))
    print("PASS: no structural error" if not e else "FAIL:\n  " + "\n  ".join(e))
    sys.exit(1 if e else 0)
