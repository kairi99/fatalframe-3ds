#!/bin/sh
# make_cia.sh ELF OUT_DIR [DISC_DIR]
# Builds the HOME-menu assets (tools/3ds/banner/make_banner.py, art cut from DISC_DIR, original art without it) and the CIA OUT_DIR/zero3ds.cia
# The banner is the layered (3D) CGFX; EXTRA_BANNER_ARGS="" makes the flat one. From a zero3ds.elf configured with -DPORT_CIA=ON. Needs uv, Pillow, numpy; makerom and bannertool are downloaded to build/tools by fetch.py.
set -eu
ELF=${1:?usage: make_cia.sh ELF OUT_DIR [DISC_DIR]}; ELF=$(cd "$(dirname "$ELF")" && pwd)/$(basename "$ELF"); OUT=${2:?}; DISC=${3:-}
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../.." && pwd)
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
if [ -n "$DISC" ]; then set -- --disc "$DISC"; else set -- --no-disc; fi
# shellcheck disable=SC2086
(cd "$ROOT" && uv run --with gltflib --with pillow --with numpy python tools/3ds/banner/make_banner.py "$@" --out "$OUT/banner" ${EXTRA_BANNER_ARGS---layered})
MAKEROM=$(cd "$ROOT" && uv run python -c "import sys; sys.path.insert(0, 'tools/3ds/banner'); import fetch; print(fetch.tool('makerom', sys.argv[1]))" "$ROOT/build/tools")
# title version = commit count: HOME keeps its cached banner until the installed version changes (owner saw the old banner after a reinstall)
VER=$(( $(git -C "$ROOT" rev-list --count HEAD 2>/dev/null || echo 1) % 65536 ))
"$MAKEROM" -f cia -o "$OUT/zero3ds.cia" -elf "$ELF" -rsf "$HERE/zero3ds.rsf" -icon "$OUT/banner/icon.smdh" -banner "$OUT/banner/banner.bnr" -target t -major $(( (VER >> 4) & 63 )) -micro $(( VER & 15 ))   # makerom takes the minor field from the NCCH (0): count goes in major.micro. shortcut: wraps at 1024 commits, then set RemasterVersion too
ls -l "$OUT/zero3ds.cia"
