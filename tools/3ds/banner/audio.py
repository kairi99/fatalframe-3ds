"""Banner jingle (task 7.30): about 3 s of a camera shutter and a low tone, 32 kHz mono 16-bit (the HOME menu plays at most 3 s).
The shutter is the game's own SE 20 (SE_SHUTTER: IOP SE parameter table row 20 -> IMG_HD file 1350 at 0x371f0, pitch 0x745 = 21.8 kHz,
PS-ADPCM) when the disc is there; otherwise an original synthesised click pair. The low tone and the tail are always synthesised."""
import wave
import numpy as np

SR = 32000
SE_BANK, SE_ADRS, SE_PITCH = 1350, 0x371F0, 0x745
K = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]

def decode_ps_adpcm(b, start, stop=True):
    out, h1, h2, o = [], 0, 0, start
    while o + 16 <= len(b):
        shift, filt = b[o] & 15, min((b[o] >> 4) & 7, 4)
        k0, k1 = K[filt]
        for i in range(28):
            n = b[o + 2 + i // 2]
            n = (n >> 4) if i & 1 else (n & 15)
            s = (n << 12) & 0xFFFF
            if s & 0x8000:
                s -= 0x10000
            v = max(-32768, min(32767, (s >> shift) + ((h1 * k0 + h2 * k1 + 32) >> 6)))
            out.append(v)
            h2, h1 = h1, v
        if stop and b[o + 1] & 1:                     # end flag
            break
        o += 16
    return np.array(out, np.float32) / 32768

def disc_shutter(d):
    x = decode_ps_adpcm(d.file(SE_BANK), SE_ADRS)
    sr = SE_PITCH / 4096 * 48000
    n = int(len(x) * SR / sr)
    x = np.interp(np.arange(n) / SR * sr, np.arange(len(x)), x)
    return x / max(1e-6, np.abs(x).max())

def proc_shutter():
    rng = np.random.RandomState(3)
    n = int(0.9 * SR)
    t = np.arange(n) / SR
    x = np.zeros(n, np.float32)
    def burst(t0, dur, amp, lp):
        i0, m = int(t0 * SR), int(dur * SR)
        e = np.exp(-np.arange(m) / (dur * SR / 5))
        w = rng.randn(m).astype(np.float32)
        for _ in range(lp):                    # crude low-pass: moving average
            w = (w + np.roll(w, 1)) / 2
        x[i0:i0 + m] += amp * e * w
    burst(0.00, 0.060, 1.0, 1); burst(0.085, 0.080, 0.8, 2)           # open, close
    burst(0.40, 0.040, 0.7, 1); burst(0.47, 0.060, 0.6, 2)            # second click: film advance
    x += 0.25 * np.sin(2 * np.pi * 900 * t) * np.exp(-t * 40)
    return x / max(1e-6, np.abs(x).max())

MENU_FILE, MENU_RATE = 1528, 48000 * 0xFFF / 0x1000   # AO000_TITLE_STR, played by title.c with pitch 0xFFF

def menu_music(d, secs=2.95):
    """Opening of the title/menu stream: stereo PS-ADPCM, 2048-byte L/R interleave -> mono 32 kHz, fade-out 0.4 s, peak -1 dBFS."""
    b = d.file(MENU_FILE)[: 4096 * 80]
    ch = [decode_ps_adpcm(b"".join(b[i:i + 2048] for i in range(k * 2048, len(b), 4096)), 0, False) for k in (0, 1)]
    n = int(secs * MENU_RATE)
    x = (ch[0][:n] + ch[1][:n]) / 2
    if len(x) < n or np.abs(x).max() < 0.01:
        raise ValueError("menu music too short or silent")
    sp = np.fft.rfft(x)
    sp[int(15500 / (MENU_RATE / 2) * (len(sp) - 1)):] = 0          # anti-alias before 32 kHz
    x = np.fft.irfft(sp, len(x))
    m = int(secs * SR)
    x = np.interp(np.arange(m) / SR * MENU_RATE, np.arange(len(x)), x)
    f = int(0.4 * SR)
    x[-f:] *= np.linspace(1, 0, f) ** 2
    return (x / np.abs(x).max() * 10 ** (-1 / 20)).astype(np.float32)

def jingle(d):
    """-> (samples float32, source text)"""
    if d is not None:
        try:
            return menu_music(d), "menu music, IMG_HD file %d (AO000_TITLE_STR)" % MENU_FILE
        except Exception:
            pass
    return shutter_jingle(d)

def shutter_jingle(d):
    n = int(2.95 * SR)
    t = np.arange(n) / SR
    out = np.zeros(n, np.float32)
    src = "original"
    sh = None
    if d is not None:
        try:
            sh, src = disc_shutter(d), "disc"
        except Exception:
            sh = None
    if sh is None:
        sh = proc_shutter()
    t0 = int(0.30 * SR)
    m = min(len(sh), n - t0)
    out[t0:t0 + m] += 0.85 * sh[:m] * np.minimum(1, (m - np.arange(m)) / (0.1 * SR))
    ts = np.clip(t - 0.30, 0, None)
    on = (t >= 0.30).astype(np.float32)
    boom = np.sin(2 * np.pi * 55 * ts) * np.exp(-ts * 1.5) * on                   # low tone, A1
    boom += 0.5 * np.sin(2 * np.pi * 82.4 * ts) * np.exp(-ts * 1.2) * on          # fifth above (E2)
    boom += 0.18 * np.sin(2 * np.pi * 110.0 * ts + 0.4 * np.sin(2 * np.pi * 0.7 * ts)) * np.exp(-ts * 0.9) * on
    pre = np.where(t < 0.30, (t / 0.30) ** 2 * 0.10, 0) * np.sin(2 * np.pi * 55 * t)   # faint rise before the click
    out += 0.55 * (boom + pre).astype(np.float32)
    out *= np.minimum(1, (n - np.arange(n)) / (0.25 * SR))                          # fade the last 0.25 s
    out = np.tanh(out * 1.2) / np.tanh(1.2)
    return (out / max(1e-6, np.abs(out).max()) * 0.9).astype(np.float32), "shutter fallback (%s)" % src

def write_wav(path, x):
    with wave.open(path, "wb") as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)   # two equal channels: the HOME Menu played beeps for the mono file (console, 7.30 review)
        w.writeframes(np.repeat((np.clip(x, -1, 1) * 32767).astype("<i2"), 2).tobytes())
