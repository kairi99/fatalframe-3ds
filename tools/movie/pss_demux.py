#!/usr/bin/env python3
"""PS2 .PSS demuxer (stdlib only).

usage: uv run python tools/movie/pss_demux.py IN.PSS OUTDIR [--no-audio]
Writes OUTDIR/<stem>.m2v (MPEG-2 video ES) and OUTDIR/<stem>.wav (PCM16) and prints a report.

Format found (see docs/phase0/0.7-movie-spike.md): MPEG-2 program stream; video = PES 0xE0;
audio = private_stream_1 (0xBD) whose payload starts with a 4-byte substream header
FF A0 00 00, then a stream of chunks: "SShd" (LE u32 size=0x18; codec, rate, channels,
interleave, loop_start, loop_end) and "SSbd" (LE u32 size; data). codec 1 = PCM16LE (verified: smooth
waveform; SPU-ADPCM decode gives noise), channels interleaved in `interleave`-byte runs (512).
"""
import mmap
import struct
import sys
import wave
from pathlib import Path

def parse_pts(b):
    return (((b[0] >> 1) & 7) << 30) | (b[1] << 22) | ((b[2] >> 1) << 15) | (b[3] << 7) | (b[4] >> 1)


def demux(path):
    """Return (video_bytes, audio_stream_bytes, info). audio_stream_bytes = concatenated SS chunk stream."""
    f = open(path, "rb")
    d = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    n = len(d)
    vid, aud = bytearray(), bytearray()
    vpts, apts, counts = [], [], {"pack": 0, "video_pes": 0, "audio_pes": 0, "other_pes": 0, "skipped_audio": 0, "resync_bytes": 0}
    i = 0
    while i + 6 <= n:
        if d[i:i + 3] != b"\0\0\1":
            j = d.find(b"\0\0\1", i)
            if j < 0:
                break
            counts["resync_bytes"] += j - i
            i = j
            continue
        sid = d[i + 3]
        if sid == 0xBA:
            counts["pack"] += 1
            i += 14 + (d[i + 13] & 7) if d[i + 4] >> 6 == 1 else 12  # MPEG-2 pack (+stuffing) / MPEG-1 pack
            continue
        ln = struct.unpack(">H", d[i + 4:i + 6])[0]
        end = i + 6 + ln
        if sid in (0xE0, 0xBD):
            hl = d[i + 8]
            pts = parse_pts(d[i + 9:i + 14]) if d[i + 7] & 0x80 else None
            pay = d[i + 9 + hl:end]
            if sid == 0xE0:
                counts["video_pes"] += 1
                vid += pay
                if pts is not None:
                    vpts.append(pts)
            else:
                if len(pay) >= 4 and pay[1] == 0xA0:
                    counts["audio_pes"] += 1
                    aud += pay[4:]
                    if pts is not None:
                        apts.append(pts)
                else:
                    counts["skipped_audio"] += 1
        else:
            counts["other_pes"] += 1
        i = end
    info = {"counts": counts, "vpts": vpts, "apts": apts}
    return bytes(vid), bytes(aud), info


def parse_ss(aud):
    """Return (hdr dict, bytes of body data) for the SShd/SSbd chunk stream."""
    j, hdr, body = 0, None, bytearray()
    while j + 8 <= len(aud):
        tag, sz = bytes(aud[j:j + 4]), struct.unpack("<I", aud[j + 4:j + 8])[0]
        if tag == b"SShd":
            v = struct.unpack("<6I", aud[j + 8:j + 32])
            h = dict(codec=v[0], rate=v[1], channels=v[2], interleave=v[3])
            if hdr and hdr != h:
                raise ValueError("audio header changed mid-stream: %r -> %r" % (hdr, h))
            hdr = h
        elif tag == b"SSbd":
            body += aud[j + 8:j + 8 + sz]
        else:
            raise ValueError("unknown audio chunk %r at %d" % (tag, j))
        j += 8 + sz
    return hdr, bytes(body)


def audio_to_pcm(hdr, body):
    """-> (rate, channels, interleaved PCM16LE bytes). codec 1 = PCM16LE with `interleave`-byte per-channel runs."""
    ch, il = hdr["channels"], hdr["interleave"]
    if hdr["codec"] != 1:
        raise ValueError("unexpected audio codec %d (only PCM16 codec 1 seen on this disc): %r" % (hdr["codec"], hdr))
    if ch == 1:
        return hdr["rate"], 1, body
    step = il * ch
    body = body[:len(body) // step * step]
    chans = [b"".join(body[o + c * il:o + (c + 1) * il] for o in range(0, len(body), step)) for c in range(ch)]
    out = bytearray(len(body))
    for c in range(ch):  # sample-interleave: bytes 2k,2k+1 of each channel
        for k in (0, 1):
            out[2 * c + k::2 * ch] = chans[c][k::2]
    return hdr["rate"], ch, bytes(out)


def count_pictures(m2v):
    """Count MPEG-2 picture_start_codes (00 00 01 00) and read frame rate / size from the sequence header."""
    n, p = 0, 0
    while True:
        p = m2v.find(b"\0\0\1\0", p)
        if p < 0:
            return n
        n += 1
        p += 4


FPS = {1: 24000 / 1001, 2: 24, 3: 25, 4: 30000 / 1001, 5: 30, 6: 50, 7: 60000 / 1001, 8: 60}


def main():
    src, outdir = Path(sys.argv[1]), Path(sys.argv[2])
    outdir.mkdir(parents=True, exist_ok=True)
    vid, aud, info = demux(src)
    (outdir / (src.stem + ".m2v")).write_bytes(vid)
    s = vid.find(b"\0\0\1\xb3")
    w, h, fcode = ((vid[s + 4] << 4) | (vid[s + 5] >> 4)), (((vid[s + 5] & 15) << 8) | vid[s + 6]), vid[s + 7] & 15
    fps = FPS[fcode]
    npic = count_pictures(vid)
    rep = {"file": src.name, "size": src.stat().st_size, "video": "%dx%d %.3f fps, %d pictures -> %.3f s" % (w, h, fps, npic, npic / fps), **info["counts"]}
    if info["vpts"]:
        rep["video_pts_span_s"] = round((info["vpts"][-1] - info["vpts"][0]) / 90000, 3)
        rep["video_first_pts_s"] = round(info["vpts"][0] / 90000, 3)
    if aud and "--no-audio" not in sys.argv:
        hdr, body = parse_ss(aud)
        rate, ch, pcm = audio_to_pcm(hdr, body)
        with wave.open(str(outdir / (src.stem + ".wav")), "wb") as wf:
            wf.setnchannels(ch), wf.setsampwidth(2), wf.setframerate(rate)
            wf.writeframes(pcm)
        samples = struct.unpack("<%dh" % (len(pcm) // 2), pcm)
        rms = (sum(x * x for x in samples[::7]) / max(1, len(samples[::7]))) ** 0.5
        rep.update(audio="codec=%d rate=%d ch=%d interleave=%d" % (hdr["codec"], rate, ch, hdr["interleave"]),
                   audio_s=round(len(pcm) / 2 / ch / rate, 3), audio_rms=round(rms, 1), audio_peak=max(map(abs, samples)))
        nz = [k for k in range(len(samples) - 1, -1, -1) if abs(samples[k]) > 300][:1]
        rep["audio_nonsilent_s"] = round((nz[0] // ch + 1) / rate, 3) if nz else 0
        if info["apts"]:
            rep["audio_first_pts_s"] = round(info["apts"][0] / 90000, 3)
        rep["av_diff_frames(audio_s-video_s)"] = round((rep["audio_s"] - npic / fps) * fps, 2)
        rep["av_diff_frames(nonsilent)"] = round((rep["audio_nonsilent_s"] - npic / fps) * fps, 2)
    for k, v in rep.items():
        print("%-18s %s" % (k, v))


if __name__ == "__main__":
    main()
