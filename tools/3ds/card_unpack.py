#!/usr/bin/env python3
"""Unpack a console memory-card copy (card_<tag>.bin from run key cardcopy=1|2, task 6.81) into a save directory for zero_headless --save DIR.

  uv run python tools/3ds/card_unpack.py card_x.bin DIR      unpack (DIR must be empty or new)
  uv run python tools/3ds/card_unpack.py --selftest          pack/unpack round trip on a synthetic card

Format: b"ZCARD1\\n", then per file: u16 name length, name, u32 size, bytes (little endian). The 3DS card directory (sdmc:/zero/save) and the host --save
directory use the same flat names (mc0.index, mc0_<path>), so the files are copied unchanged.
"""
import os, re, struct, sys, tempfile

MAGIC = b"ZCARD1\n"
NAME_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._~-]{0,254}$")


def parse(blob):
    if blob[:7] != MAGIC:
        raise ValueError("not a card copy (magic)")
    i, out = 7, []
    while i < len(blob):
        if i + 2 > len(blob): raise ValueError("truncated header")
        (nl,) = struct.unpack_from("<H", blob, i); i += 2
        name = blob[i:i + nl].decode("ascii", "strict"); i += nl
        if not NAME_RE.match(name): raise ValueError("bad file name %r" % name)
        if i + 4 > len(blob): raise ValueError("truncated header")
        (sz,) = struct.unpack_from("<I", blob, i); i += 4
        if i + sz > len(blob): raise ValueError("truncated file %s" % name)
        out.append((name, blob[i:i + sz])); i += sz
    return out


def unpack(path, d):
    files = parse(open(path, "rb").read())
    os.makedirs(d, exist_ok=True)
    if os.listdir(d): raise SystemExit("%s is not empty" % d)
    for name, data in files:
        with open(os.path.join(d, name), "wb") as f: f.write(data)
    return files


def pack(files):  # test helper, same bytes as card_copy() in plat_3ds.c
    return MAGIC + b"".join(struct.pack("<H", len(n)) + n.encode() + struct.pack("<I", len(b)) + b for n, b in files)


def selftest():
    files = [("mc0.index", b"FFMC" + bytes(range(200))), ("mc0_BASCUS-97129~SAVE0", os.urandom(5000)), ("mc0_empty", b"")]
    with tempfile.TemporaryDirectory() as t:
        b = os.path.join(t, "card_x.bin"); open(b, "wb").write(pack(files))
        got = unpack(b, os.path.join(t, "save"))
        assert got == files
        for n, data in files: assert open(os.path.join(t, "save", n), "rb").read() == data
        for bad in (MAGIC + b"\x03\x00a/b" + bytes(4), MAGIC + b"\x01\x00a\xff\xff\xff\xff", b"junk"):
            try: parse(bad); raise AssertionError("accepted bad input")
            except ValueError: pass
    print("card_unpack selftest OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]: selftest()
    elif len(sys.argv) == 3: print("%d files unpacked into %s" % (len(unpack(sys.argv[1], sys.argv[2])), sys.argv[2]))
    else: sys.exit(__doc__)
