"""Drop REL entries whose symbol is absolute (SHN_ABS) from a 32-bit little-endian ARM ELF (task 2.1).

Why: --emit-relocs keeps the (already resolved) relocations of port/hal/vu1_progs.c's VU1 microprogram labels,
which are absolute symbols (byte offsets into VU1 micro memory, e.g. DRAWTYPE2 = 0x590). 3dsxtool treats every
ABS32 relocation as "add the load base" and aborts with "Relocation to invalid address!". These words must NOT
move with the load address, so removing their relocation entries is exactly right.
usage: elf_drop_abs_relocs.py in.elf out.elf"""
import struct, sys

data = bytearray(open(sys.argv[1], 'rb').read())
assert data[:4] == b'\x7fELF' and data[4] == 1 and data[5] == 1, "need ELF32 LE"
shoff, = struct.unpack_from('<I', data, 0x20)
shentsize, shnum = struct.unpack_from('<HH', data, 0x2e)
secs = [struct.unpack_from('<10I', data, shoff + i * shentsize) for i in range(shnum)]
# (name, type, flags, addr, offset, size, link, info, addralign, entsize)
dropped = 0
for i, s in enumerate(secs):
    if s[1] != 9:  # SHT_REL
        continue
    off, size, link = s[4], s[5], s[6]
    symoff, symsize = secs[link][4], secs[link][5]
    keep = bytearray()
    for e in range(0, size, 8):
        r_offset, r_info = struct.unpack_from('<II', data, off + e)
        sym = r_info >> 8
        shndx = struct.unpack_from('<H', data, symoff + sym * 16 + 14)[0]
        if shndx == 0xfff1 and sym != 0:
            dropped += 1
        else:
            keep += data[off + e:off + e + 8]
    data[off:off + len(keep)] = keep
    struct.pack_into('<I', data, shoff + i * shentsize + 20, len(keep))
open(sys.argv[2], 'wb').write(data)
print("dropped %d relocations against absolute symbols" % dropped)
