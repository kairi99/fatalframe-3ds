"""bin2c.py in.bin out.c symbol  -> `const unsigned char symbol[]` (4-byte aligned) and `const unsigned int symbol_size` (stdlib only)"""
import sys

src, dst, sym = sys.argv[1:4]
d = open(src, "rb").read()
body = ",".join(str(b) for b in d)
open(dst, "w").write(
    "const unsigned char %s[%d] __attribute__((aligned(4))) = {%s};\nconst unsigned int %s_size = %d;\n" % (sym, len(d), body, sym, len(d)))
