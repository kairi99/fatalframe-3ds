#!/usr/bin/env python3
"""Import a PS2 .psu save export or a PCSX2 folder memory card into the port's save blobs.

Usage (standard library only):
    uv run python tools/saves/psu_import.py INPUT --out SAVEDIR

INPUT is a .psu file, or a directory (a PCSX2 folder memory card, or one game folder of it).
SAVEDIR is the directory the port was started with (--save DIR / the 3DS save dir); the blobs
are written there in the layout of port/hal/mc.c:
    mc0.index        "FFMC", u32 version=1, u32 count, count * 120-byte records
                     (char path[96], u32 attr, u32 size, u8 created[8], u8 modified[8])
    mc0_<path>       file contents, '/' in <path> replaced by '~'
Existing entries are kept; entries with the same path are replaced.

PSU format (as used by mymc / PS2 Save Builder; from the published format, UNTESTED against a
real export: no sample was available): a series of 512-byte entry headers
    u16 mode, u16 pad, u32 size, u8 created[8], u32 sector, u32 checksum, u8 modified[8],
    u8 pad[32], char name[32] (offset 0x40), u8 pad[416]
the first is the save directory (mode has 0x20 set, size = number of entries that follow),
then "." and "..", then one header per file followed by its data padded to a multiple of 1024.
Times are (0, sec, min, hour, day, month, year_lo, year_hi) as in sceMcStDateTime.
PCSX2 folder cards: each game is a subdirectory; "_pcsx2_*" files are PCSX2 bookkeeping and
are skipped. Timestamps there come from the host file system and are not carried over (a
fixed 2004-01-01 is used, as the port does for files it creates).
The game uses one directory level only; deeper trees are rejected.
"""
import argparse
import os
import struct
import sys

IDX = "mc0.index"
REC = 120
MAXREC = 256
ATTR_DIR, ATTR_FILE = 0x8427, 0x8497
DEFAULT_TIME = bytes([0, 0, 0, 0, 1, 1, 0xD4, 0x07])


def load_index(out):
    p = os.path.join(out, IDX)
    if not os.path.exists(p):
        return {}
    b = open(p, "rb").read()
    if b[:4] != b"FFMC" or struct.unpack_from("<I", b, 4)[0] != 1:
        sys.exit("existing %s is not a valid index" % p)
    n = struct.unpack_from("<I", b, 8)[0]
    recs = {}
    for i in range(n):
        r = b[12 + i * REC: 12 + (i + 1) * REC]
        path = r[:96].split(b"\0")[0].decode("ascii")
        attr, size = struct.unpack_from("<II", r, 96)
        recs[path] = [attr, size, r[104:112], r[112:120]]
    return recs


def save_index(out, recs):
    if len(recs) > MAXREC:
        sys.exit("too many entries (%d > %d)" % (len(recs), MAXREC))
    b = bytearray(b"FFMC" + struct.pack("<II", 1, len(recs)))
    for path, (attr, size, ct, mt) in recs.items():
        if len(path) > 95:
            sys.exit("path too long: " + path)
        b += path.encode("ascii").ljust(96, b"\0") + struct.pack("<II", attr, size) + ct + mt
    tmp = os.path.join(out, IDX + ".tmp")
    open(tmp, "wb").write(b)
    os.replace(tmp, os.path.join(out, IDX))


def put_file(out, recs, path, data, ct, mt):
    if len(path.rsplit("/", 1)[-1]) > 31:
        sys.exit("name longer than 31 characters: " + path)
    open(os.path.join(out, "mc0_" + path.replace("/", "~")), "wb").write(data)
    recs[path] = [ATTR_FILE, len(data), ct, mt]


def import_psu(path, out, recs):
    b = open(path, "rb").read()
    pos, root = 0, None
    while pos + 512 <= len(b):
        mode, _, size = struct.unpack_from("<HHI", b, pos)
        ct = b[pos + 8:pos + 16]
        mt = b[pos + 24:pos + 32]
        name = b[pos + 64:pos + 96].split(b"\0")[0].decode("ascii")
        pos += 512
        if mode & 0x20:  # directory
            if root is None:
                root = name
                recs[root] = [ATTR_DIR, 0, ct, mt]
            continue  # "." and ".." carry nothing
        if root is None:
            sys.exit("PSU has a file before its directory entry")
        data = b[pos:pos + size]
        if len(data) != size:
            sys.exit("PSU truncated in " + name)
        pos += (size + 1023) // 1024 * 1024
        put_file(out, recs, root + "/" + name, data, ct, mt)
    return root


def import_folder(path, out, recs):
    subdirs = [d for d in sorted(os.listdir(path)) if os.path.isdir(os.path.join(path, d))]
    if not subdirs:  # a single game folder
        path, subdirs = os.path.dirname(os.path.abspath(path)), [os.path.basename(os.path.abspath(path))]
    for d in subdirs:
        recs[d] = [ATTR_DIR, 0, DEFAULT_TIME, DEFAULT_TIME]
        for f in sorted(os.listdir(os.path.join(path, d))):
            fp = os.path.join(path, d, f)
            if f.startswith("_pcsx2_") or not os.path.isfile(fp):
                continue
            put_file(out, recs, d + "/" + f, open(fp, "rb").read(), DEFAULT_TIME, DEFAULT_TIME)
    return ", ".join(subdirs)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("input")
    ap.add_argument("--out", required=True, help="port save directory")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    recs = load_index(a.out)
    what = import_folder(a.input, a.out, recs) if os.path.isdir(a.input) else import_psu(a.input, a.out, recs)
    save_index(a.out, recs)
    print("imported %s; index now has %d entries" % (what, len(recs)))


if __name__ == "__main__":
    main()
