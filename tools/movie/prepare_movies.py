#!/usr/bin/env python3
"""Transcode every movie of the user's disc to .zmv for the 3DS player (task 7.2). Reuses transcode.py.

usage: uv run python tools/movie/prepare_movies.py <iso-or-extracted-dir> <outdir> [--variant both|mvd|sw] [--only NAME ...] [--jobs N]
Needs ffmpeg on PATH (and 7z when the input is an ISO). <outdir> must be under build/ (game data never leaves it).
Output: <outdir>/mvd/<NAME>.zmv (H.264 for the MVD hardware decoder, run setting movie=mvd) and
        <outdir>/sw/<NAME>.zmv  (MPEG-1 for the software path, movie=sw). Copy one of the two folders' files to sdmc:/zero/movie/.
NAME is the PSS file stem (SCN0010, TECMO ...), the name the game asks for. DUMMY.PSS is not referenced by the game and is skipped.
An ISO is read-only: the PSS files are extracted to <outdir>/_src (deleted afterwards unless --keep-src)."""
import argparse
import shutil
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import transcode  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
KIND = {"mvd": "h264", "sw": "mpeg1"}


def one(src, outdir, kinds):
    src, outdir = Path(src), Path(outdir)
    raw = outdir / "_raw"
    transcode.transcode(src, raw, [KIND[k] for k in kinds])
    sizes = {}
    for k in kinds:
        d = outdir / k
        d.mkdir(parents=True, exist_ok=True)
        dst = d / (src.stem + ".zmv")
        (raw / ("%s.%s.zmv" % (src.stem, KIND[k]))).replace(dst)
        sizes[k] = dst.stat().st_size
    shutil.rmtree(outdir / "work" / src.stem, ignore_errors=True)   # demuxed PCM / ES scratch is large
    return src.stem, sizes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("source")
    ap.add_argument("outdir")
    ap.add_argument("--variant", default="both", choices=["both", "mvd", "sw"])
    ap.add_argument("--only", nargs="*", default=[], help="stems to convert (default: all)")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--keep-src", action="store_true")
    a = ap.parse_args()
    out = Path(a.outdir).resolve()
    if (ROOT / "build").resolve() not in out.parents:
        sys.exit("outdir must be below %s (git-ignored)" % (ROOT / "build"))
    src = Path(a.source)
    if not src.exists():
        sys.exit("no such input: %s" % src)
    out.mkdir(parents=True, exist_ok=True)
    only = {s.upper() for s in a.only}
    extracted = None
    if src.is_file():
        extracted = out / "_src"
        cmd = ["7z", "x", "-y", "-bso0", "-bsp0", "-o" + str(extracted), str(src)]
        cmd += ["-ir!%s.PSS" % s for s in sorted(only)] if only else ["-ir!*.PSS"]
        subprocess.run(cmd, check=True)
        src = extracted
    files = sorted(p for p in src.rglob("*") if p.suffix.upper() == ".PSS" and p.stem.upper() != "DUMMY" and (not only or p.stem.upper() in only))
    if not files:
        sys.exit("no .PSS files found under %s" % src)
    kinds = ["mvd", "sw"] if a.variant == "both" else [a.variant]
    tot = dict.fromkeys(kinds, 0)
    with ProcessPoolExecutor(a.jobs) as ex:
        for stem, sizes in ex.map(one, files, [out] * len(files), [kinds] * len(files)):
            print(stem, {k: "%.2f MB" % (v / 1e6) for k, v in sizes.items()}, flush=True)
            for k, v in sizes.items():
                tot[k] += v
    print("converted %d movies; total %s" % (len(files), {k: "%.1f MB" % (v / 1e6) for k, v in tot.items()}))
    shutil.rmtree(out / "_raw", ignore_errors=True)
    shutil.rmtree(out / "work", ignore_errors=True)
    if extracted and not a.keep_src:
        shutil.rmtree(extracted, ignore_errors=True)


if __name__ == "__main__":
    main()
