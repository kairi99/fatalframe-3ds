"""Banner layer art (task 7.30). Every layer has two sources:
  * disc_*  : cut from the user's own disc at build time (recipe = file id + TIM2 offset + crop + tint; nothing is stored in the repo)
  * proc_*  : original procedural drawing (no game content), used when the disc is missing or a recipe fails.
Each layer function returns a PIL RGBA image of the final texture size. Randomness is seeded: same input, same output."""
import math
import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

from disc import Disc, tim2_at

SIZES = {"back": (256, 256), "fog": (256, 64), "rope": (256, 64), "photo": (256, 256), "title": (256, 128), "title3d": (256, 128), "talisman": (64, 128)}

# ---- disc recipes: (IMG_HD index, offset of the TIM2 in that file) ----
R_BACK = (108, 80)        # 512x256 moonlit mansion gate (a chapter picture)
R_GHOST = (417, 0)        # 192x128 album photo: pale ghost in front of a window (the other candidate: 421 = blurred face)
R_ICON_GHOST = (421, 0)   # 192x128 album photo: blurred glowing face; reads better at 48x48
R_TITLE = 259             # title screen, 11 TIM2 tiles of a 640x448 picture (layout below)
TITLE_TILES = [(0, 0), (512, 0), (512, 128), (0, 256), (256, 256), (512, 256)] + [(x, 384) for x in (0, 128, 256, 384, 512)]

def _tim(d, rec):
    return Image.fromarray(tim2_at(d.file(rec[0]), rec[1]))

def _title_full(d):
    b = d.file(R_TITLE)
    out = Image.new("RGBA", (640, 448))
    p, n = 0, 0
    while n < len(TITLE_TILES):
        p = b.find(b"TIM2", p)
        if p < 0:
            raise ValueError("title tiles missing")
        im = tim2_at(b, p)
        if im is not None:
            out.paste(Image.fromarray(im), TITLE_TILES[n])
            n += 1
        p += 4
    return out

# ---- helpers ----
def noise(w, h, cells, seed, octaves=4):
    """fractal value noise in 0..1, shape (h, w)"""
    rng = np.random.RandomState(seed)
    acc = np.zeros((h, w), np.float32)
    amp, tot = 1.0, 0.0
    for o in range(octaves):
        cx, cy = max(2, int(cells[0] * 2 ** o)), max(2, int(cells[1] * 2 ** o))
        g = rng.rand(cy, cx).astype(np.float32)
        acc += amp * np.asarray(Image.fromarray((g * 255).astype(np.uint8)).resize((w, h), Image.BICUBIC), np.float32) / 255
        tot += amp
        amp *= 0.5
    return acc / tot

def vignette(w, h, k=0.55):
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    r = np.sqrt(((x - w / 2) / (w / 2)) ** 2 + ((y - h / 2) / (h / 2)) ** 2) / 1.414
    return np.clip(1 - k * r ** 2, 0, 1)

def arr(im):
    return np.asarray(im.convert("RGBA"), np.float32)

def img(a):
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8), "RGBA")

def tint(a, color, amount):
    lum = (a[..., 0] * .3 + a[..., 1] * .59 + a[..., 2] * .11)[..., None]
    c = np.array(color, np.float32)[None, None, :] / 255
    a = a.copy()
    a[..., :3] = a[..., :3] * (1 - amount) + lum * c * amount
    return a

def quantize(im, bits):
    """ordered dither to the texture format (bits per channel tuple, e.g. (5,6,5) or (4,4,4,4)) and expand back, so the CGFX texture
    packing (a plain right shift) loses nothing more"""
    a = arr(im)
    bayer = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], np.float32) / 16 - 0.5
    h, w = a.shape[:2]
    t = np.tile(bayer, (h // 4 + 1, w // 4 + 1))[:h, :w]
    for c, nb in enumerate(bits):
        lv = (1 << nb) - 1
        q = np.clip(np.round(a[..., c] / 255 * lv + t), 0, lv)
        a[..., c] = np.round(q * 255 / lv)
    if len(bits) == 3:
        a[..., 3] = 255
    return img(a)

def font(size, bold=True):
    for n in (("DejaVuSerif-Bold.ttf", "NotoSerif-Bold.ttf", "LiberationSerif-Bold.ttf", "Georgia Bold.ttf", "georgiab.ttf", "Times New Roman Bold.ttf")
              if bold else ("DejaVuSerif.ttf",)):
        try:
            return ImageFont.truetype(n, size)
        except OSError:
            pass
    return ImageFont.load_default(size=size)

# ---- BACK ----
def disc_back(d):
    src = _tim(d, R_BACK).convert("RGB").crop((0, 0, 427, 256))          # 5:3, the moon and the gate roof
    a = arr(src.resize((256, 256), Image.LANCZOS))
    a = tint(a, (150, 190, 205), 0.55) * 1.55 + 6
    return _finish_back(a)

def _finish_back(a):
    h, w = a.shape[:2]
    a[..., :3] *= vignette(w, h, 0.5)[..., None]
    f = noise(w, h, (3, 2), 11) ** 1.5                                      # fog baked into the lower half
    g = np.clip((np.mgrid[0:h, 0:w][0] / h - 0.35) * 2.2, 0, 1) * f * 0.55
    a[..., :3] = a[..., :3] * (1 - g[..., None]) + np.array([150, 170, 185], np.float32) * g[..., None]
    a[..., 3] = 255
    return img(a)

def proc_back():
    w = h = 256
    rng = np.random.RandomState(1)
    y = np.linspace(0, 1, h, dtype=np.float32)[:, None]
    sky = np.zeros((h, w, 4), np.float32)
    sky[..., 0] = 14 + 26 * y; sky[..., 1] = 22 + 38 * y; sky[..., 2] = 40 + 46 * y; sky[..., 3] = 255
    im = img(sky)
    dr = ImageDraw.Draw(im)
    dr.ellipse((38, 26, 70, 58), fill=(205, 215, 220, 255))                  # moon
    im = im.filter(ImageFilter.GaussianBlur(1.2)); dr = ImageDraw.Draw(im)
    wood, dark = (34, 30, 30, 255), (18, 16, 18, 255)
    for x0 in (86, 170):                                                    # two gate posts
        dr.rectangle((x0, 100, x0 + 14, 236), fill=wood)
    dr.rectangle((70, 112, 200, 126), fill=wood)                            # cross beam
    dr.polygon([(44, 100), (128, 66), (212, 100), (200, 108), (128, 84), (56, 108)], fill=dark)   # curved roof
    for k in range(5):                                                      # distant trees
        x = 20 + k * 50 + int(rng.randint(-8, 8))
        dr.polygon([(x - 28, 256), (x, 150 + int(rng.randint(0, 30))), (x + 28, 256)], fill=(12, 18, 22, 255))
    a = arr(im.filter(ImageFilter.GaussianBlur(0.8)))
    a[..., :3] += (noise(w, h, (40, 40), 5, 2)[..., None] - 0.5) * 14
    return _finish_back(a)

# ---- FOG (original) ----
def proc_fog():
    w, h = SIZES["fog"]
    n = noise(w, h, (4, 2), 21, 5)
    n = np.clip((n - 0.35) * 2.2, 0, 1)
    y = np.linspace(0, 1, h)[:, None]; x = np.linspace(0, 1, w)[None, :]
    edge = np.sin(np.pi * y) ** 1.2 * np.clip(np.minimum(x, 1 - x) * 8, 0, 1)
    a = np.zeros((h, w, 4), np.float32)
    a[..., 0], a[..., 1], a[..., 2] = 178, 192, 202
    a[..., 3] = 255 * 0.62 * n * edge
    return img(a)

# ---- MIDDLE: sacred rope with paper streamers (original) ----
def proc_rope():
    S = 4
    W, H = SIZES["rope"][0] * S, SIZES["rope"][1] * S
    im = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    dr = ImageDraw.Draw(im)
    def sag(t):                                                              # catenary-like droop, t in 0..1 -> (x, y)
        return 6 * S + t * (W - 12 * S), 10 * S + 9 * S * math.sin(math.pi * t)
    pts = [sag(i / 160) for i in range(161)]
    r = 3.6 * S
    # shide first (behind the rope): folded paper zigzags hanging from three points
    for t in (0.2, 0.5, 0.8):
        x, y = sag(t)
        for dx in (-1.0, 1.0):
            x0 = x + dx * 3.2 * S
            seg = 9
            top = y + r * 0.6
            for k in range(seg):
                ya, yb = top + k * 4.6 * S, top + (k + 1) * 4.6 * S
                lean = 3.0 * S if k % 2 == 0 else -3.0 * S
                shade = 238 - (k % 2) * 34
                dr.polygon([(x0 - 2.8 * S, ya), (x0 + 2.8 * S, ya), (x0 + 2.8 * S + lean, yb), (x0 - 2.8 * S + lean, yb)], fill=(shade, shade - 3, shade - 14, 255), outline=(150, 142, 120, 255))
    # rope: straw-coloured, two twisted strands (alternating dark/light dashes along the curve)
    for i in range(len(pts) - 1):
        (xa, ya), (xb, yb) = pts[i], pts[i + 1]
        base = (178, 148, 82) if (i // 3) % 2 == 0 else (120, 92, 46)
        dr.line([(xa, ya), (xb, yb)], fill=base + (255,), width=int(2 * r))
    for i in range(0, len(pts) - 1, 2):
        (xa, ya), (xb, yb) = pts[i], pts[i + 1]
        o = r * 0.55 * math.sin(i * 0.9)
        dr.line([(xa, ya + o), (xb, yb + o)], fill=(214, 186, 112, 255) if i % 4 == 0 else (88, 66, 32, 255), width=int(r * 0.55))
    for t in (0.02, 0.98):                                                   # frayed ends
        x, y = sag(t)
        for k in range(7):
            dr.line([(x, y), (x + (k - 3) * 2.2 * S * (1 if t < .5 else -1), y + 8 * S)], fill=(190, 160, 90, 255), width=S)
    im = im.resize(SIZES["rope"], Image.LANCZOS)
    a = arr(im)
    a[..., :3] *= (0.78 + 0.22 * noise(*SIZES["rope"], (60, 8), 3, 2))[..., None]    # dusty
    return img(a)

# ---- FRONT: old photograph ----
PHOTO_WIN = (16, 16, 240, 204)          # picture window inside the 256x256 paper (x0, y0, x1, y1)

def _photo_content(src, crop, gamma=0.62, gain=1.25):
    x0, y0, x1, y1 = PHOTO_WIN
    c = src.convert("RGB").crop(crop).resize((x1 - x0, y1 - y0), Image.BICUBIC).filter(ImageFilter.GaussianBlur(1.6))
    a = arr(c)
    lum = a[..., :3].mean(-1, keepdims=True)
    a[..., :3] = np.clip(((a[..., :3] * 0.6 + lum * 0.4) / 255) ** gamma * 255 * gain, 0, 255)   # album thumbnails are very dark
    a = tint(a, (214, 196, 156), 0.7)                                              # sepia
    return a

def _paper(seed=7):
    w, h = SIZES["photo"]
    n = noise(w, h, (6, 6), seed, 5)
    a = np.zeros((h, w, 4), np.float32)
    a[..., 0] = 226 + 22 * n; a[..., 1] = 212 + 22 * n; a[..., 2] = 178 + 24 * n; a[..., 3] = 255
    stain = noise(w, h, (3, 3), seed + 4, 3)
    a[..., :3] *= (0.86 + 0.2 * np.clip(stain, 0.2, 1))[..., None]
    y, x = np.mgrid[0:h, 0:w]
    edge = np.minimum(np.minimum(x, w - 1 - x), np.minimum(y, h - 1 - y)).astype(np.float32)
    a[..., :3] *= np.clip(0.55 + edge / 22, 0, 1)[..., None]                       # darkened worn edge
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).rounded_rectangle((1, 1, w - 2, h - 2), 8, fill=255)
    a[..., 3] = np.asarray(mask.filter(ImageFilter.GaussianBlur(0.8)), np.float32)
    return a

def _assemble_photo(content):
    a = _paper()
    x0, y0, x1, y1 = PHOTO_WIN
    pw, ph = x1 - x0, y1 - y0
    c = content.copy()
    c[..., :3] *= vignette(pw, ph, 0.7)[..., None]
    rng = np.random.RandomState(9)
    c[..., :3] += (rng.rand(ph, pw, 1).astype(np.float32) - 0.5) * 16              # grain
    inner = (slice(y0, y1), slice(x0, x1))
    a[inner + (slice(0, 3),)] = c[..., :3]
    a[y0 - 1:y0, x0:x1, :3] *= 0.6; a[y1:y1 + 1, x0:x1, :3] *= 0.6                 # print edge
    im = img(a)
    dr = ImageDraw.Draw(im)
    for _ in range(9):                                                              # scratches and dust on the print
        x = int(rng.randint(x0, x1)); y = int(rng.randint(y0, y1)); l = int(rng.randint(6, 40))
        dr.line([(x, y), (x + int(rng.randint(-4, 5)), y + l)], fill=(236, 230, 214, 90), width=1)
    return im

def disc_photo(d):
    return _assemble_photo(_photo_content(_tim(d, R_GHOST), (20, 0, 176, 128)))

def proc_ghost_src():
    """a 192x128 dim room with a pale, blurred figure (original drawing)"""
    w, h = 192, 128
    im = Image.new("RGB", (w, h), (18, 20, 26))
    dr = ImageDraw.Draw(im)
    dr.rectangle((118, 20, 168, 84), fill=(34, 52, 96))                            # window
    for x in (118, 135, 151, 168):
        dr.line([(x, 20), (x, 84)], fill=(14, 16, 22), width=2)
    dr.line([(118, 52), (168, 52)], fill=(14, 16, 22), width=2)
    dr.rectangle((0, 100, w, h), fill=(26, 22, 20))
    fig = Image.new("L", (w, h), 0)
    fd = ImageDraw.Draw(fig)
    fd.ellipse((62, 22, 88, 52), fill=200)
    fd.polygon([(54, 56), (96, 56), (112, 128), (38, 128)], fill=170)
    fd.polygon([(46, 70), (58, 60), (66, 96), (50, 100)], fill=150)
    fig = fig.filter(ImageFilter.GaussianBlur(4))
    base = arr(im)
    f = np.asarray(fig, np.float32)[..., None] / 255
    base[..., :3] = base[..., :3] * (1 - 0.8 * f) + np.array([214, 226, 240], np.float32) * 0.8 * f
    return img(base)

def proc_photo():
    return _assemble_photo(_photo_content(proc_ghost_src(), (10, 0, 166, 128)))

# ---- TITLE ----
def disc_title(d):
    full = _title_full(d).crop((48, 24, 592, 270))                                  # "FATAL FRAME" without the tag line
    a = arr(full)
    key = np.clip((a[..., 0] - 0.6 * a[..., 2] - 25) / 60, 0, 1)                    # orange-white letters, not the purple glow
    key = np.asarray(Image.fromarray((key * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.GaussianBlur(0.8)), np.float32) / 255
    a[..., 3] = 255 * key
    a[..., :3] = np.clip(a[..., :3] * 1.12, 0, 255)
    im = img(a)
    w, h = SIZES["title"]
    scale = min(w / im.width, h / im.height)
    im = im.resize((int(im.width * scale), int(im.height * scale)), Image.LANCZOS)
    out = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    out.paste(im, ((w - im.width) // 2, (h - im.height) // 2))
    return out

def proc_title():
    w, h = SIZES["title"]
    S = 3
    im = Image.new("RGBA", (w * S, h * S), (0, 0, 0, 0))
    dr = ImageDraw.Draw(im)
    f1, f2 = font(70 * S), font(46 * S)
    dr.text((w * S // 2, 40 * S), "Fatal", font=f1, fill=(214, 120, 84, 255), anchor="mm", stroke_width=2 * S, stroke_fill=(70, 20, 20, 255))
    dr.text((w * S // 2 + 14 * S, 94 * S), "Frame", font=f2, fill=(226, 180, 150, 255), anchor="mm", stroke_width=2 * S, stroke_fill=(70, 20, 20, 255))
    return im.resize((w, h), Image.LANCZOS)

# ---- icon: the photo again, tilted on a dark ground ----
def make_icon(d_or_none, photo):
    """48x48 RGBA from the (already built) photo layer; the ghost close-up of R_ICON_GHOST replaces the picture when the disc is present"""
    S = 8
    p = photo
    if d_or_none is not None:
        try:
            p = _assemble_photo(_photo_content(_tim(d_or_none, R_ICON_GHOST), (45, 8, 152, 98), 0.45, 1.5))
        except Exception:
            p = photo
    base = Image.new("RGBA", (48 * S, 48 * S), (0, 0, 0, 255))
    a = arr(base)
    a[..., :3] = np.array([20, 26, 34], np.float32) * vignette(48 * S, 48 * S, 0.6)[..., None] + 8
    base = img(a)
    ph = p.crop((0, 0, 256, 256)).rotate(7, resample=Image.BICUBIC, expand=True).resize((int(40 * S * 1.02), int(40 * S * 1.02)), Image.LANCZOS)
    shadow = Image.new("RGBA", base.size, (0, 0, 0, 0))
    shadow.paste((0, 0, 0, 150), (int(4.5 * S) + 3 * S, int(4.5 * S) + 3 * S, int(4.5 * S) + 3 * S + ph.width, int(4.5 * S) + 3 * S + ph.height), ph.split()[3])
    base.alpha_composite(shadow.filter(ImageFilter.GaussianBlur(S)))
    base.alpha_composite(ph, (int(4.5 * S), int(4.0 * S)))
    return base.resize((48, 48), Image.LANCZOS)

# ---- the title logo, cleanly keyed out of the title screen (no background, no dark fringe) ----
def logo_cutout(d):
    full = _title_full(d).crop((48, 24, 592, 270))
    a = arr(full)
    key = np.clip((a[..., 0] - 0.6 * a[..., 2] - 25) / 60, 0, 1)
    k8 = Image.fromarray((key * 255).astype(np.uint8))
    core = k8.point(lambda v: 255 if v > 128 else 0).filter(ImageFilter.MinFilter(3)).filter(ImageFilter.MaxFilter(3))   # opening: drops specks
    region = core.filter(ImageFilter.MaxFilter(5))                                                                   # where letters may be
    alpha = np.asarray(k8.filter(ImageFilter.GaussianBlur(0.7)), np.float32) / 255 * (np.asarray(region, np.float32) / 255)
    alpha = np.clip((alpha - 0.15) / 0.7, 0, 1)
    mk = alpha > 0.2                                                      # drop small isolated blobs (title-screen leftovers), 8-connected flood fill
    seen = np.zeros_like(mk); keep = np.zeros_like(mk); H_, W_ = mk.shape
    for y0, x0 in zip(*np.nonzero(mk)):
        if seen[y0, x0]: continue
        comp, stack = [], [(y0, x0)]; seen[y0, x0] = True
        while stack:
            y, x = stack.pop(); comp.append((y, x))
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    yy, xx = y + dy, x + dx
                    if 0 <= yy < H_ and 0 <= xx < W_ and mk[yy, xx] and not seen[yy, xx]:
                        seen[yy, xx] = True; stack.append((yy, xx))
        if len(comp) >= 150:
            for y, x in comp: keep[y, x] = True
    alpha = alpha * np.asarray(Image.fromarray(keep.astype(np.uint8) * 255).filter(ImageFilter.MaxFilter(5)), np.float32) / 255
    solid = np.asarray(core.filter(ImageFilter.MinFilter(3)), np.float32)[..., None] / 255            # interior pixels only
    num = np.stack([np.asarray(Image.fromarray(np.clip(a[..., c] * solid[..., 0], 0, 255).astype(np.uint8)).filter(ImageFilter.GaussianBlur(3)), np.float32) for c in range(3)], -1)
    den = np.asarray(Image.fromarray((solid[..., 0] * 255).astype(np.uint8)).filter(ImageFilter.GaussianBlur(3)), np.float32)[..., None] / 255
    fill = num / np.maximum(den, 1e-3)                                                                  # nearest letter colour, spread outward
    rgb = np.where(solid > 0.5, a[..., :3], fill)
    rgb = np.where(den > 0.02, rgb, a[..., :3])
    out = np.zeros(a.shape, np.float32); out[..., :3] = np.clip(rgb * 1.08, 0, 255); out[..., 3] = alpha * 255
    im = img(out)
    bb = im.getchannel("A").point(lambda v: 255 if v > 20 else 0).getbbox()
    return im.crop(bb)

def fit_logo(im, size=(256, 128)):
    w, h = size
    sc = min(w / im.width, h / im.height)
    im = im.resize((max(1, int(im.width * sc)), max(1, int(im.height * sc))), Image.LANCZOS)
    out = Image.new("RGBA", size, (0, 0, 0, 0)); out.paste(im, ((w - im.width) // 2, (h - im.height) // 2))
    return out

# ---- 3D title letters: own font, filled with the colours of the disc logo ----
def _logo_gradient(d):
    """three colours (top, middle, bottom) of the letter pixels of the disc's title logo; None without the disc"""
    try:
        a = arr(_title_full(d).crop((48, 24, 592, 270)))
    except Exception:
        return None
    key = (a[..., 0] - 0.6 * a[..., 2]) > 60
    cols = []
    for lo, hi in ((0.1, 0.4), (0.4, 0.7), (0.7, 0.95)):
        m = key[int(lo * key.shape[0]):int(hi * key.shape[0])]
        px = a[int(lo * key.shape[0]):int(hi * key.shape[0])][m]
        cols.append(tuple(px[:, :3].mean(0)) if len(px) else (200, 120, 90))
    return cols

def title3d(d=None):
    w, h = SIZES["title3d"]
    S = 3
    cols = (d is not None and _logo_gradient(d)) or [(240, 170, 130), (210, 90, 60), (140, 40, 40)]
    mask = Image.new("L", (w * S, h * S), 0)
    md = ImageDraw.Draw(mask)
    md.text((w * S // 2, 38 * S), "FATAL", font=font(66 * S), fill=255, anchor="mm")
    md.text((w * S // 2 + 6 * S, 96 * S), "FRAME", font=font(48 * S), fill=255, anchor="mm")
    m = np.asarray(mask.resize((w, h), Image.LANCZOS), np.float32) / 255
    y = np.linspace(0, 1, h, dtype=np.float32)[:, None, None]
    c = np.array(cols, np.float32)
    g = np.where(y < 0.5, c[0] + (c[1] - c[0]) * (y / 0.5), c[1] + (c[2] - c[1]) * ((y - 0.5) / 0.5))
    g = np.broadcast_to(g, (h, w, 3)) * (0.9 + 0.1 * noise(w, h, (20, 10), 8, 2))[..., None]
    out = np.zeros((h, w, 4), np.float32); out[..., :3] = g; out[..., 3] = (m > 0.45) * 255
    return img(out)

def talisman():
    from models import talisman_tex
    return talisman_tex()

R_CAMERA = (102, 94080)   # 256x256 item picture of the game's camera on transparent black (item menu)

def ghost(src, size=48, ss=8):
    """cold, translucent, soft 'spectral' version of an RGBA picture (alpha = shape): blue-white tint, glow, a faint offset second exposure.
    Returns an opaque size x size RGBA on a dark blue ground (SMDH icons have no alpha)."""
    bb = src.getchannel("A").point(lambda v: 255 if v > 24 else 0).getbbox() or (0, 0) + src.size
    c = src.crop(bb)
    side = int(max(c.size) * 1.1)
    sq = Image.new("RGBA", (side, side), (0, 0, 0, 0)); sq.paste(c, ((side - c.width) // 2, (side - c.height) // 2))
    sq = sq.resize((size * ss, size * ss), Image.LANCZOS)
    a = arr(sq)
    lum = np.clip((a[..., :3] @ np.array([.3, .59, .11], np.float32)) / 255 * 2.4, 0, 1)
    al = a[..., 3] / 255
    def blur(m, r): return np.asarray(Image.fromarray((np.clip(m, 0, 1) * 255).astype(np.uint8)).filter(ImageFilter.GaussianBlur(r)), np.float32) / 255
    rim = np.clip(al - blur(al, 0.9 * ss), 0, 1) * 2.5                      # pale outline keeps the silhouette readable
    body = np.clip(al * (0.15 + 0.85 * lum) + rim * 0.55, 0, 1)             # dark lens stays dark, pale body
    body = blur(body, 0.25 * ss)
    second = np.roll(blur(al * (0.3 + 0.7 * lum), 0.5 * ss), (int(-0.9 * ss), int(1.3 * ss)), (0, 1)) * 0.25
    glow = blur(al, 1.4 * ss) * 0.28 * (1 - np.clip(al * 1.5, 0, 1))      # soft outer halo only outside the shape
    m = np.clip(body * 0.92 + second + glow, 0, 0.95)
    bg = np.array([6, 10, 22], np.float32) + 8 * vignette(size * ss, size * ss, 0.7)[..., None]
    cold = np.array([120, 175, 235], np.float32); white = np.array([232, 246, 255], np.float32)
    tone = cold + (white - cold) * np.clip(lum * 1.1, 0, 1)[..., None]
    rgb = bg * (1 - m[..., None]) + tone * m[..., None]
    out = np.concatenate([rgb, np.full(rgb.shape[:2] + (1,), 255, np.float32)], -1)
    return img(out).resize((size, size), Image.LANCZOS)

def disc_camera_icon(d):
    return ghost(_tim(d, R_CAMERA))

def proc_camera_icon():
    """no disc: the original box camera of models.py, ghost-treated"""
    import scene
    big = scene.render_eye({}, 0.0, 0.0, 4, objs=[scene.Obj("camera", scene.models.camera_model(), (0.2, 1.4, 0.0), (0, 40.0, -14.0))], bg=(0, 0, 0), raw=True)
    big = big.crop((200 * 4 - 66 * 4, 120 * 4 - 66 * 4, 200 * 4 + 66 * 4, 120 * 4 + 66 * 4)).convert("RGBA")
    big.putalpha(big.convert("L").point(lambda v: 255 if v > 6 else 0))
    return ghost(big)

LAYERS = {"logo": (lambda d: fit_logo(logo_cutout(d)), lambda: fit_logo(proc_logo()))}

def proc_logo():
    """plain 'FATAL FRAME' in a free font (no disc), the same two-line look as the title; filled with a fixed warm gradient"""
    im = title3d(None)
    return im.crop(im.getchannel("A").point(lambda v: 255 if v > 20 else 0).getbbox())
def build_layers(disc_dir, log=print):
    """-> ({name: RGBA image}, {name: 'disc' | 'original'}, Disc or None)"""
    d = None
    if disc_dir:
        try:
            d = Disc(disc_dir)
        except Exception as e:
            log("disc not readable (%s): original art only" % e)
    out, src = {}, {}
    for k, (fd, fp) in LAYERS.items():
        im = None
        if d is not None and fd is not None:
            try:
                im = fd(d)
                src[k] = "disc"
            except Exception as e:
                log("layer %s: disc recipe failed (%r), original art used" % (k, e))
        if im is None:
            im = fp()
            src[k] = "original"
        out[k] = im
    return out, src, d
