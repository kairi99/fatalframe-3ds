"""zero3ds HOME-menu assets (task 7.30): icon, SMDH, banner with jingle, previews.

usage: uv run python tools/3ds/banner/make_banner.py --disc /path/to/disc --out build/banner [--layered] [--no-disc]

Art comes from the user's own disc at build time (art.py recipes); every layer has an original procedural fallback. Outputs go under --out
(build/, git-ignored) and are never committed:
  layers/*.png            the five sprite textures (back, fog, rope, photo, title)
  icon/icon48.png, icon24.png
  jingle.wav, jingle.bcwav
  banner.glb              the layered scene (three depth groups, looping animation): input of pycgfx
  banner.cgfx             layered CGFX (only with --layered)
  banner.bnr              CBMD: the layered CGFX if --layered worked, else bannertool's flat banner with the composited frame
  icon.smdh
  preview/                banner_stereo.png (left | right eye), banner_loop.gif, icon_1x.png, icon_4x.png
  recipe.txt              what came from the disc and what is original
Needs Pillow and numpy (--layered also gltflib). The download of makerom/bannertool is in fetch.py."""
import argparse, os, struct, subprocess, sys
import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import art, audio, fetch, scene, check_cgfx   # noqa: E402

ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
TITLE, SUBTITLE, PUBLISHER = "Fatal Frame", "zero3ds (unofficial port)", "fan port"
EYE = 0.7                                   # preview eye offset (world units): about +-1.4 units of interaxial distance

def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("%s failed: %s%s" % (os.path.basename(cmd[0]), r.stdout, r.stderr))
    return r.stdout

def tex_images(L):
    """the textures as the CGFX stores them: back RGB565, the others RGBA4 (dithered once here; the CGFX packer then only shifts)"""
    return {k: (art.quantize(v, (5, 6, 5)).convert("RGB") if k == "back" else art.quantize(v, (4, 4, 4, 4))) for k, v in L.items()}

def layered_cgfx(tools_dir, out):
    """glTF -> CGFX with pycgfx (MIT, https://github.com/skyfloogle/pycgfx, pinned commit, source audited). Returns the CGFX bytes."""
    src = fetch.pycgfx(tools_dir)
    sys.path.insert(0, src)
    import gltflib, importlib
    pc = importlib.import_module("main")
    import cgfx.swizzler as sw
    from cgfx.txob import TextureFormat
    orig = sw.to_txob
    sw.to_txob = lambda im, *a, **k: orig(im, TextureFormat.RGB565 if im.mode == "RGB" else TextureFormat.RGBA4)   # opaque back layer in 565
    g = gltflib.GLTF.load(os.path.join(out, "banner.glb"), load_file_resources=True)
    c = pc.convert_gltf(g)
    CF = type(c.data.models["COMMON"].materials[list(c.data.models["COMMON"].materials)[0]].material_color.constant[0])
    spec = {mt.name: mt for mt in scene.all_mats()}
    for name in c.data.models["COMMON"].materials:            # no specular lift; ambient and emission as the preview renderer assumes
        m = c.data.models["COMMON"].materials[name]
        m.material_color.constant[0] = CF(0, 0, 0, 1)
        mt = spec[name]
        m.material_color.ambient = CF(*(x * mt.ambient for x in mt.color[:3]), 1)
        m.material_color.emission = CF(*mt.emission, 0)
    from cgfx.sobj import BillboardMode
    bones = c.data.models["COMMON"].skeleton.bones
    for o in scene.SCENE:                                      # HOME turns the model: the logo bone faces the camera, as bannertool's banner bone does
        bones[o.name].billboard_mode = BillboardMode.YAxial
    data = bytearray(pc.write(c))
    im = 0x14 + struct.unpack_from("<I", data, 0x18)[0]          # pycgfx's IMAG size excludes the 8-byte header; bannertool's template (and 3dbrew) include it
    if data[im:im + 4] == b"IMAG":
        struct.pack_into("<I", data, im + 4, len(data) - im)
    return bytes(data)

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--disc", help="directory with IMG_HD.BIN and IMG_BD.BIN (omitted or unreadable: original art only)")
    ap.add_argument("--out", default="build/banner")
    ap.add_argument("--tools", default=os.path.join(ROOT, "build", "tools"))
    ap.add_argument("--layered", action="store_true", help="write the layered CGFX with pycgfx (downloads and runs third-party code, see fetch.py)")
    ap.add_argument("--no-disc", action="store_true", help="ignore the disc, use only the original art")
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    for s in ("layers", "icon", "preview"):
        os.makedirs(os.path.join(out, s), exist_ok=True)
    bt = fetch.tool("bannertool", a.tools)

    L, src, d = art.build_layers(None if a.no_disc else a.disc)
    for k, v in L.items():
        v.save(os.path.join(out, "layers", k + ".png"))
    prev = os.path.join(out, "preview")

    # the logo cut-out at 4x (grey and black ground) and the camera picture the icon is made from
    if d is not None and src["logo"] == "disc":
        cut = art.logo_cutout(d)
        for nm, c in (("grey", (128, 128, 128, 255)), ("black", (0, 0, 0, 255))):
            bgim = Image.new("RGBA", cut.size, c); bgim.alpha_composite(cut)
            bgim.resize((cut.width * 4, cut.height * 4), Image.LANCZOS).save(os.path.join(prev, "logo_cutout_4x_%s.png" % nm))
    # icon: ghost of the game's camera (disc) or of the original box camera (no disc)
    cam_src = "original box camera (models.py)"
    try:
        if d is None: raise ValueError("no disc")
        ic = art.disc_camera_icon(d)
        cs = art._tim(d, art.R_CAMERA)
        bgim = Image.new("RGBA", cs.size, (128, 128, 128, 255)); bgim.alpha_composite(cs)
        bgim.resize((cs.width * 4, cs.height * 4), Image.NEAREST).save(os.path.join(prev, "camera_source_4x.png"))
        cam_src = "disc IMG_HD %d, TIM2 at %#x" % art.R_CAMERA
    except Exception as e:
        print("camera icon from the disc failed (%r): original camera" % (e,))
        ic = art.proc_camera_icon()
    ic.save(os.path.join(out, "icon", "icon48.png"))
    ic.resize((24, 24), Image.LANCZOS).save(os.path.join(out, "icon", "icon24.png"))
    ic.resize((48, 48), Image.NEAREST).save(os.path.join(prev, "icon_1x.png"))
    ic.resize((192, 192), Image.NEAREST).save(os.path.join(prev, "icon_4x.png"))

    # jingle
    snd, snd_src = audio.jingle(d)
    audio.write_wav(os.path.join(out, "jingle.wav"), snd)
    run([bt, "makecwav", "-i", os.path.join(out, "jingle.wav"), "-o", os.path.join(out, "jingle.bcwav")])

    # scene, previews (grey ground shows the transparency; one eye pair on black)
    T = tex_images(L)
    open(os.path.join(out, "banner.glb"), "wb").write(scene.build_glb(T))
    PL = {k: v.convert("RGBA") for k, v in T.items()}          # what the console samples (quantised)
    for nm, bg in (("grey", (0.5, 0.5, 0.5)), ("black", (0, 0, 0))):
        st = Image.new("RGB", (800, 240))
        st.paste(scene.render_eye(PL, 0.0, -EYE, bg=bg), (0, 0)); st.paste(scene.render_eye(PL, 0.0, EYE, bg=bg), (400, 0))
        st.save(os.path.join(prev, "banner_stereo_%s.png" % nm))
    frames = []
    for k in range(int(scene.LOOP / scene.KEY_DT)):
        t = k * scene.KEY_DT
        f = Image.new("RGB", (800, 240)); f.paste(scene.render_eye(PL, t, -EYE, 1, bg=(0.5, 0.5, 0.5)), (0, 0)); f.paste(scene.render_eye(PL, t, EYE, 1, bg=(0.5, 0.5, 0.5)), (400, 0))
        frames.append(f.quantize(128, dither=Image.FLOYDSTEINBERG))
    frames[0].save(os.path.join(prev, "banner_loop.gif"), save_all=True, append_images=frames[1:], duration=int(scene.KEY_DT * 1000), loop=0)

    # banner
    cgfx_path = os.path.join(out, "banner.cgfx")
    layered = False
    if a.layered:
        open(cgfx_path, "wb").write(layered_cgfx(a.tools, out))
        e, info = check_cgfx.check(open(cgfx_path, "rb").read())
        if e:
            raise RuntimeError("layered CGFX failed the structure check: %s" % e)
        layered = True
    bnr = os.path.join(out, "banner.bnr")
    flat = scene.render_eye(PL, 0.0, 0.0, bg=(0.04, 0.04, 0.06)).crop((0, 20, 400, 220)).resize((256, 128), Image.LANCZOS)
    flat.save(os.path.join(out, "banner_flat.png"))
    if layered:
        run([bt, "makebanner", "-ci", cgfx_path, "-a", os.path.join(out, "jingle.wav"), "-o", bnr])
    else:
        run([bt, "makebanner", "-i", os.path.join(out, "banner_flat.png"), "-a", os.path.join(out, "jingle.wav"), "-o", bnr])
    e, info = check_cgfx.check(check_cgfx.unwrap(open(bnr, "rb").read()))
    if e:
        raise RuntimeError("banner CGFX failed the structure check: %s" % e)

    # SMDH
    run([bt, "makesmdh", "-s", TITLE, "-l", SUBTITLE, "-p", PUBLISHER, "-i", os.path.join(out, "icon", "icon48.png"), "-f", "visible,allow3d,recordusage,new3ds",
         "-o", os.path.join(out, "icon.smdh")])

    with open(os.path.join(out, "recipe.txt"), "w") as f:
        f.write("layers: " + ", ".join("%s=%s" % kv for kv in src.items()) + "\n")
        f.write("icon: ghost of %s\njingle: %s\n" % (cam_src, snd_src))
        f.write("banner: %s\n" % ("layered CGFX (pycgfx)" if layered else "FLAT bannertool banner with the composited frame (layered CGFX not requested/available)"))
    print(open(os.path.join(out, "recipe.txt")).read())
    print("wrote", out)

if __name__ == "__main__":
    main()
