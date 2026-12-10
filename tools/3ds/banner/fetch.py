"""Download the open-source tools the banner/CIA build needs into build/tools (git-ignored), checking pinned SHA-256 sums.
  makerom 0.19.0   https://github.com/3DSGuy/Project_CTR/releases/tag/makerom-v0.19.0   (CIA)
  bannertool 1.2.3 https://github.com/carstene1ns/3ds-bannertool/releases/tag/1.2.3      (SMDH, banner, BCWAV, LZ11)
                   prebuilt for Linux x86_64 and Windows; on macOS and other CPUs it is built from the pinned source tarball (needs cmake >= 3.28 and a C++17 compiler)
  pycgfx           https://github.com/skyfloogle/pycgfx  (MIT; glTF -> layered CGFX; only for --layered; source audited, imports only struct/enum/PIL/gltflib)"""
import hashlib, io, os, platform, shutil, stat, subprocess, sys, tarfile, tempfile, urllib.request, zipfile

MR = "https://github.com/3DSGuy/Project_CTR/releases/download/makerom-v0.19.0/makerom-v0.19.0-%s.zip"
BT = "https://github.com/carstene1ns/3ds-bannertool/releases/download/1.2.3/"
PYCGFX = ("https://github.com/skyfloogle/pycgfx/archive/6c2e0cd53a5f4c3265b9aa9a1f30806f8291116e.zip",
          "d16c384bc06c442c928d43c7322684bbb8c6254d6eda7d68fb59932d5c90439e")   # commit 6c2e0cd (2026-12-09); main.py checked equal to the audited main branch copy
MAKEROM = {"linux": (MR % "ubuntu_x86_64", "287b809dec064e0ad597e3d272c49ecb7eed41693d5ee6fef9d8a8aa24c2497e", "makerom"),
           "win": (MR % "win_x86_64", "88df4455e60556374e202d507f54ee03fac7493ec9554ab853157524b6d69db0", "makerom.exe"),
           "mac-x64": (MR % "macos_x86_64", "a52563e5549cd2dd84e9b8d1cb0d1fdf15ea9bd0f6241e2e178fe4e4bf3a9277", "makerom"),
           "mac-arm": (MR % "macos_arm64", "ea222647bf362d1aa0d8b7570dc65e7968ce6b3d7b103e9cc815a99698d930e0", "makerom")}
BT_SRC = (BT + "bannertool-1.2.3.tar.gz", "3ae61ff21c7762e75ba37a57f248cc0d6a9d4bff92207c57f7420a86dfbd08e6")
BANNERTOOL = {"linux": (BT + "bannertool-1.2.3-linux.tar.gz", "748519d200519db18e9fd00c332ac32f5411e41230258291e89953a76c1f7155", "bannertool-1.2.3-linux/bannertool"),
              "win": (BT + "bannertool-1.2.3-windows.zip", "d0f277bd875e2ad411844378155d27afe124780fcccbd81d9a594e886e2dd3c4", "bannertool-1.2.3-windows/bannertool.exe")}

def host():
    s, m = platform.system(), platform.machine().lower()
    if s == "Linux":
        return "linux" if m in ("x86_64", "amd64") else "linux-other"
    return "win" if s == "Windows" else "mac-arm" if s == "Darwin" and m in ("arm64", "aarch64") else "mac-x64" if s == "Darwin" else "other"

def _get(url, sha):
    data = urllib.request.urlopen(url, timeout=120).read()
    if hashlib.sha256(data).hexdigest() != sha:
        raise RuntimeError("checksum mismatch for " + url)
    return data

def _extract(data, member, dest):
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    if data[:2] == b"PK":
        with zipfile.ZipFile(io.BytesIO(data)) as z:
            blob = z.read(member if member in z.namelist() else os.path.basename(member))
    else:
        with tarfile.open(fileobj=io.BytesIO(data)) as t:
            blob = t.extractfile(member).read()
    open(dest, "wb").write(blob)
    os.chmod(dest, os.stat(dest).st_mode | stat.S_IXUSR)

def _build_bannertool(dest):
    """no prebuilt binary for this machine: build the pinned source tarball with cmake"""
    for t in ("cmake", "c++"):
        if not shutil.which(t):
            raise RuntimeError("bannertool has no prebuilt binary for %s; to build it from source install %s (cmake >= 3.28 and a C++17 compiler)" % (host(), t))
    with tempfile.TemporaryDirectory() as tmp:
        with tarfile.open(fileobj=io.BytesIO(_get(*BT_SRC))) as t:
            t.extractall(tmp)
        src, bld = os.path.join(tmp, "bannertool-1.2.3"), os.path.join(tmp, "bld")
        subprocess.run(["cmake", "-S", src, "-B", bld, "-DCMAKE_BUILD_TYPE=Release"], check=True)
        subprocess.run(["cmake", "--build", bld], check=True)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        shutil.copy(os.path.join(bld, "bannertool"), dest)

def tool(name, tools_dir):
    """path of makerom / bannertool in tools_dir, downloaded (or built) when missing"""
    h = host()
    table = MAKEROM if name == "makerom" else BANNERTOOL
    if h not in table:
        dest = os.path.join(tools_dir, name, name)
        if name == "bannertool" and h != "other":
            if not os.path.exists(dest):
                _build_bannertool(dest)
            return dest
        raise RuntimeError("no prebuilt %s for %s: build it from source (https://github.com/3DSGuy/Project_CTR, tag makerom-v0.19.0) and put it at %s" % (name, h, dest))
    url, sha, member = table[h]
    dest = os.path.join(tools_dir, name, os.path.basename(member))
    if not os.path.exists(dest):
        _extract(_get(url, sha), member, dest)
    return dest

def pycgfx(tools_dir):
    dest = os.path.join(tools_dir, "pycgfx")
    if not os.path.isdir(dest):
        os.makedirs(dest)
        with zipfile.ZipFile(io.BytesIO(_get(*PYCGFX))) as z:
            z.extractall(dest)
    return os.path.join(dest, os.listdir(dest)[0])
