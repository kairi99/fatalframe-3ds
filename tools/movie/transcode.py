#!/usr/bin/env python3
"""PSS -> .zmv for the 3DS movie player (stdlib + ffmpeg on PATH).

usage: uv run python tools/movie/transcode.py [--variant h264|mpeg1|both] [--out DIR] [--jobs N] FILE.PSS...
Output (default build/movie/out/): <stem>.h264.zmv (MVD hardware path) and <stem>.mpeg1.zmv (software path).

.zmv layout, all little-endian:
  header 64 B: "ZMV1", version=1, vcodec (1 H.264 Annex-B, 2 MPEG-1 ES), acodec (1 IMA-ADPCM WAV blocks),
               vwidth, vheight (coded size), fps_num, fps_den, nframes, rate, channels,
               ablock_bytes, ablock_samples, nablocks, flags (bit0: video pre-rotated 90deg CW for 3DS fb), 0
  then chunks sorted by time: u32 type (1 video AU, 2 audio block), u32 size, u32 pts_us, payload.
  H.264 AU = Annex-B NALs (4-byte start codes; SPS/PPS repeated before each IDR; no SEI/AUD).
  MPEG-1 AU = one picture plus any preceding sequence/GOP header.
  Audio block = one IMA-ADPCM WAV block (ablock_bytes), ablock_samples samples per channel.
  Audio blocks are emitted AUDIO_LEAD_US ahead of the video so the player's audio ring stays filled.
"""
import argparse
import re
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import pss_demux  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
FPS_NUM, FPS_DEN = 30000, 1001
RATE, ABLOCK = 32000, 2048          # 32 kHz ~ ndsp native 32728; IMA block 2048 B = 2041 samples/ch = 63.8 ms
AUDIO_LEAD_US = 400_000
VF = "yadif=mode=0:parity=bff,scale=320:240:flags=lanczos,fps=%d/%d,setsar=1,format=yuv420p" % (FPS_NUM, FPS_DEN)
# H.264 for MVD: Constrained Baseline L3.0 (CAVLC, no B-frames, 1 ref, 1 slice/frame), 240x320 = source rotated 90deg CW.
H264_CMD = ["-vf", VF + ",transpose=1", "-c:v", "libx264", "-profile:v", "baseline", "-level", "3.0", "-bf", "0", "-refs", "1",
            "-g", "60", "-crf", "20", "-maxrate", "1500k", "-bufsize", "3000k",
            "-x264-params", "repeat-headers=1:aud=0:slices=1", "-f", "h264"]
# Software path: decode cost on ARM11 scales with bitrate (measured on PC: 0.3 ms/frame @400k, 0.7 @1000k) -> 600k default.
M1_KBPS = 600
def mpeg1_cmd():
    return ["-vf", VF, "-c:v", "mpeg1video", "-b:v", "%dk" % M1_KBPS, "-maxrate", "%dk" % (M1_KBPS * 3 // 2), "-bufsize", "400k",
            "-g", "15", "-bf", "0", "-f", "mpeg1video"]
AUDIO_CMD = ["-ar", str(RATE), "-ac", "2", "-c:a", "adpcm_ima_wav", "-block_size", str(ABLOCK)]


def ffmpeg(*a):
    subprocess.run(["ffmpeg", "-v", "error", "-y", *map(str, a)], check=True)


def split_nals(es):
    """-> list of (nal_type_byte_offset_start, payload) split at 00 00 01 start codes (trailing zeros trimmed)."""
    pos = [m.start() for m in re.finditer(b"\0\0\1", es)]
    out = []
    for a, b in zip(pos, pos[1:] + [len(es)]):
        out.append(es[a + 3:b].rstrip(b"\0") if b != len(es) else es[a + 3:])
    return out


def h264_aus(es):
    aus, cur, has_slice = [], [], False
    for nal in split_nals(es):
        t = nal[0] & 31
        if t in (6, 9):
            continue
        if (t in (1, 5, 7, 8)) and has_slice:
            aus.append(b"".join(cur)), cur.clear()
            has_slice = False
        cur.append(b"\0\0\0\1" + nal)
        has_slice |= t in (1, 5)
    if cur:
        aus.append(b"".join(cur))
    return aus


def mpeg1_aus(es):
    aus, cur, has_pic = [], [], False
    pos = [m.start() for m in re.finditer(b"\0\0\1[\x00\xb3\xb8\xb7]", es)]
    for a, b in zip(pos, pos[1:] + [len(es)]):
        code = es[a + 3]
        if code == 0xB7:
            continue
        if has_pic and code in (0x00, 0xB3, 0xB8):
            aus.append(b"".join(cur)), cur.clear()
            has_pic = False
        cur.append(es[a:b])
        has_pic |= code == 0x00
    if cur:
        aus.append(b"".join(cur))
    return aus


def read_ima_wav(path):
    d = Path(path).read_bytes()
    p, fmt, data = 12, None, None
    while p + 8 <= len(d):
        tag, sz = d[p:p + 4], struct.unpack("<I", d[p + 4:p + 8])[0]
        if tag == b"fmt ":
            fmt = struct.unpack("<HHIIHHHH", d[p + 8:p + 28])
        elif tag == b"data":
            data = d[p + 8:p + 8 + sz]
        p += 8 + sz + (sz & 1)
    assert fmt and fmt[0] == 0x11 and fmt[4] == ABLOCK, fmt
    return fmt[7], [data[o:o + ABLOCK] for o in range(0, len(data), ABLOCK)]


def pack(variant, aus, spb, ablocks):
    vc, (w, h), flags = (1, (240, 320), 1) if variant == "h264" else (2, (320, 240), 0)
    out = bytearray(struct.pack("<4s14I", b"ZMV1", 1, vc, 1, w, h, FPS_NUM, FPS_DEN, len(aus), RATE, 2, ABLOCK, spb, len(ablocks), flags) + b"\0" * 4)
    assert len(out) == 64
    ev = [(k * FPS_DEN * 1_000_000 // FPS_NUM,) * 2 + (1, x) for k, x in enumerate(aus)]
    # audio block i plays at i*spb/RATE but is stored AUDIO_LEAD_US early; entries: (store_time, pts, kind, payload)
    ev += [(max(0, i * spb * 1_000_000 // RATE - AUDIO_LEAD_US), i * spb * 1_000_000 // RATE, 2, x) for i, x in enumerate(ablocks)]
    for _, pts, kind, payload in sorted(ev, key=lambda e: (e[0], -e[2])):
        out += struct.pack("<III", kind, len(payload), pts) + payload
    return bytes(out)


def transcode(src, outdir, variants):
    src, outdir = Path(src), Path(outdir)
    work = outdir.parent / "work" / src.stem
    work.mkdir(parents=True, exist_ok=True), outdir.mkdir(parents=True, exist_ok=True)
    vid, aud, _ = pss_demux.demux(src)
    hdr, body = pss_demux.parse_ss(aud)
    rate, ch, pcm = pss_demux.audio_to_pcm(hdr, body)
    import wave
    with wave.open(str(work / "a.wav"), "wb") as wf:
        wf.setnchannels(ch), wf.setsampwidth(2), wf.setframerate(rate), wf.writeframes(pcm)
    (work / "v.m2v").write_bytes(vid)
    ffmpeg("-i", work / "a.wav", *AUDIO_CMD, work / "a_ima.wav")
    spb, ablocks = read_ima_wav(work / "a_ima.wav")
    npic = pss_demux.count_pictures(vid)
    res = {}
    for v in variants:
        raw = work / ("v.264" if v == "h264" else "v.m1v")
        ffmpeg("-f", "mpegvideo", "-i", work / "v.m2v", *(H264_CMD if v == "h264" else mpeg1_cmd()), raw)
        aus = (h264_aus if v == "h264" else mpeg1_aus)(raw.read_bytes())
        assert len(aus) == npic, "%s %s: %d AUs vs %d source pictures" % (src.name, v, len(aus), npic)
        o = outdir / ("%s.%s.zmv" % (src.stem, v))
        o.write_bytes(pack(v, aus, spb, ablocks))
        res[v] = o.stat().st_size
    return src.name, npic, len(ablocks) * spb / RATE, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="+")
    ap.add_argument("--variant", default="both", choices=["h264", "mpeg1", "both"])
    ap.add_argument("--out", default=str(ROOT / "build/movie/out"))
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--m1-kbps", type=int, default=M1_KBPS)
    a = ap.parse_args()
    globals()["M1_KBPS"] = a.m1_kbps
    vs = ["h264", "mpeg1"] if a.variant == "both" else [a.variant]
    with ProcessPoolExecutor(a.jobs) as ex:
        for name, npic, asec, res in ex.map(transcode, a.files, [a.out] * len(a.files), [vs] * len(a.files)):
            print(name, "frames=%d video=%.1fs audio=%.1fs" % (npic, npic * FPS_DEN / FPS_NUM, asec), res, flush=True)


if __name__ == "__main__":
    main()
