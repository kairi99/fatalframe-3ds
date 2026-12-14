#!/usr/bin/env bash
# One-step installer for Linux and macOS.
#   ./install.sh /path/to/FatalFrame.iso [--yes] [--no-movies]
# Installs the tools that are missing (asks once before it uses sudo), builds the HOME-menu CIA from your own disc dump
# and leaves build/sdcard/, a folder you copy to the root of the SD card. Safe to run again: finished steps are skipped.
set -eu

SLUS_SHA1=5ac4626e0d76218e977b01f4fae5948de9a1755e
ISO=""
YES=0
MOVIES=1

say() { printf '\n== %s\n' "$*"; }
die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

usage() {
    cat <<'EOF'
usage: ./install.sh /path/to/FatalFrame.iso [--yes] [--no-movies]
  --yes         do not ask before installing missing tools (with sudo)
  --no-movies   skip the movie conversion (slow); the game then has no movie scenes
EOF
}

for a in "$@"; do
    case "$a" in
        --yes|-y) YES=1 ;;
        --no-movies) MOVIES=0 ;;
        -h|--help) usage; exit 0 ;;
        -*) usage; die "unknown option: $a" ;;
        *) [ -z "$ISO" ] || die "more than one disc path given"; ISO=$a ;;
    esac
done
[ -n "$ISO" ] || ISO=${FF_ISO:-}      # install.ps1 hands the disc path over in the environment (no quoting through wsl.exe)
[ -n "$ISO" ] || { usage; exit 1; }
[ -f "$ISO" ] || die "disc image not found: $ISO"

cd "$(dirname "$0")"
ROOT=$(pwd)
case "$ROOT" in *[[:space:]]*) die "the folder of this repository has a space in its path ($ROOT). Move it to a path without spaces." ;; esac
ISO=$(cd "$(dirname "$ISO")" && pwd)/$(basename "$ISO")

# ---------------------------------------------------------------- OS and package manager
OS=$(uname -s)
PM=""
case "$OS" in
    Linux)
        if have apt-get; then PM=apt
        elif have dnf; then PM=dnf
        elif have pacman; then PM=pacman
        else die "no apt, dnf or pacman found. Install the tools of docs/INSTALL.md by hand (manual steps)."; fi ;;
    Darwin)
        have brew || die "Homebrew is needed on macOS: install it from https://brew.sh and run this script again."
        PM=brew ;;
    *) die "unsupported system: $OS (Windows: use install.bat)" ;;
esac

export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export PATH="$HOME/.local/bin:$DEVKITPRO/tools/bin:$ROOT/build/bin:$PATH"

# ---------------------------------------------------------------- what is missing?
cmake_ok() {
    have cmake || return 1
    # shellcheck disable=SC2046
    set -- $(cmake --version | sed -n '1s/.* \([0-9][0-9]*\)\.\([0-9][0-9]*\).*/\1 \2/p')
    [ -n "${2:-}" ] && { [ "$1" -gt 3 ] || { [ "$1" -eq 3 ] && [ "$2" -ge 20 ]; }; }
}
sevenzip_ok() { have 7z || have 7zz || have 7za; }
dkp_ok() {
    [ -d "$DEVKITPRO/devkitARM" ] && [ -f "$DEVKITPRO/libctru/include/citro3d.h" ] && [ -x "$DEVKITPRO/tools/bin/3dsxtool" ] && [ -x "$DEVKITPRO/tools/bin/smdhtool" ]
}

MISSING=""        # tools, for the message
PKGS=""           # system packages (sudo)
NEED_UV=0
NEED_DKP=""       # "", "pacman" (devkitPro pacman missing too) or "3ds-dev"
add() { MISSING="$MISSING $1"; }

have git || { add git; PKGS="$PKGS git"; }
cmake_ok || { add "cmake(>=3.20)"; PKGS="$PKGS cmake"; }
have ninja || { add ninja; case $PM in apt|dnf) PKGS="$PKGS ninja-build" ;; *) PKGS="$PKGS ninja" ;; esac; }
sevenzip_ok || {
    add 7z
    case $PM in apt) PKGS="$PKGS p7zip-full" ;; dnf) PKGS="$PKGS 7zip" ;; pacman) PKGS="$PKGS p7zip" ;; brew) PKGS="$PKGS sevenzip" ;; esac
}
if [ "$MOVIES" = 1 ] && ! have ffmpeg; then
    add ffmpeg
    case $PM in dnf) PKGS="$PKGS ffmpeg-free" ;; *) PKGS="$PKGS ffmpeg" ;; esac
fi
have curl || { [ "$PM" = brew ] || { add curl; PKGS="$PKGS curl"; }; }
if ! have uv; then
    add uv
    case $PM in pacman|brew) PKGS="$PKGS uv" ;; *) NEED_UV=1 ;; esac
fi
if ! dkp_ok; then
    if have dkp-pacman || [ -x "$DEVKITPRO/pacman/bin/pacman" ]; then NEED_DKP=3ds-dev; add "devkitPro 3ds-dev"
    else NEED_DKP=pacman; add "devkitPro pacman + 3ds-dev"; fi
fi

SUDO=""
[ "$(id -u)" = 0 ] || SUDO=sudo

if [ -n "$MISSING" ]; then
    say "Missing tools:$MISSING"
    [ -z "$PKGS" ] || echo "  $PM packages to install: $PKGS"
    [ "$NEED_UV" = 0 ] || echo "  uv: the official installer https://astral.sh/uv/install.sh (installs into ~/.local/bin, no sudo)"
    case $NEED_DKP in
        pacman) echo "  devkitPro: the official installer from devkitpro.org, then 'dkp-pacman -S 3ds-dev' (installs into $DEVKITPRO)" ;;
        3ds-dev) echo "  devkitPro: 'dkp-pacman -S 3ds-dev'" ;;
    esac
    if [ "$PM" != brew ] && { [ -n "$PKGS" ] || [ -n "$NEED_DKP" ]; }; then echo "  The installs above use sudo."; fi
    if [ "$YES" != 1 ]; then
        printf 'Install these now? [y/N] '
        read -r ans || ans=n
        case "$ans" in y|Y|yes|YES) ;; *) die "stopped. Install the tools by hand (docs/INSTALL.md) or run again with --yes." ;; esac
    fi

    if [ -n "$PKGS" ]; then
        say "Installing packages: $PKGS"
        # PKGS is a plain list of package names: word splitting is wanted here
        # shellcheck disable=SC2086
        case $PM in
            apt) $SUDO apt-get update && $SUDO apt-get install -y $PKGS ;;
            dnf) $SUDO dnf install -y $PKGS ;;
            pacman) $SUDO pacman -S --needed --noconfirm $PKGS ;;
            brew) brew install $PKGS ;;
        esac
    fi
    if [ "$NEED_UV" = 1 ]; then
        say "Installing uv"
        curl -LsSf https://astral.sh/uv/install.sh | sh
    fi
    if [ "$NEED_DKP" = pacman ]; then
        say "Installing devkitPro pacman"
        T=$(mktemp -d)
        case $PM in
            apt)
                curl -fsSL -o "$T/install-devkitpro-pacman" https://apt.devkitpro.org/install-devkitpro-pacman
                chmod +x "$T/install-devkitpro-pacman"
                $SUDO "$T/install-devkitpro-pacman" ;;
            brew)
                curl -fsSL -o "$T/dkp.pkg" https://github.com/devkitPro/pacman/releases/latest/download/devkitpro-pacman-installer.pkg
                $SUDO installer -pkg "$T/dkp.pkg" -target / ;;
            *)
                rm -rf "$T"
                die "devkitPro has no automatic installer for this system. Follow https://devkitpro.org/wiki/devkitPro_pacman, then run this script again." ;;
        esac
        rm -rf "$T"
        NEED_DKP=3ds-dev
    fi
    if [ "$NEED_DKP" = 3ds-dev ]; then
        say "Installing devkitPro 3ds-dev"
        DKPAC=$(command -v dkp-pacman || echo "$DEVKITPRO/pacman/bin/pacman")
        $SUDO "$DKPAC" -S --needed --noconfirm 3ds-dev
    fi
    hash -r
    export PATH="$HOME/.local/bin:$PATH"
    cmake_ok || die "cmake 3.20 or newer is needed (found: $(cmake --version 2>/dev/null | head -n 1 || echo none)). Install a newer cmake and run again."
    have uv || die "uv is still not on PATH. Open a new terminal and run this script again."
    dkp_ok || die "devkitPro 3ds-dev is not complete in $DEVKITPRO. Set DEVKITPRO to its folder and run again."
else
    echo "All tools are present. Nothing to install."
fi

# a 7z command under that name (some systems only have 7zz or 7za)
if ! have 7z; then
    mkdir -p build/bin
    ln -sf "$(command -v 7zz || command -v 7za)" build/bin/7z
fi

sha1_of() { if have sha1sum; then sha1sum "$1" | cut -d' ' -f1; else shasum -a 1 "$1" | cut -d' ' -f1; fi; }
size_of() { wc -c < "$1" | tr -d ' '; }

# ---------------------------------------------------------------- sources
say "Sources: Himuro submodule and port patch"
git submodule update --init third_party/Himuro
if git -C third_party/Himuro apply --check -R ../../patches/himuro-port.patch >/dev/null 2>&1; then
    echo "patch already applied"
else
    git -C third_party/Himuro apply ../../patches/himuro-port.patch
    echo "patch applied"
fi

# ---------------------------------------------------------------- disc
say "Disc: extract the ISO to disc/"
if [ ! -f disc/SLUS_203.88 ] || [ ! -f disc/IMG_BD.BIN ]; then
    7z x -y -odisc "$ISO" >/dev/null || die "7z could not read $ISO. Is it a complete ISO of the disc?"
else
    echo "disc/ is already extracted"
fi
[ -f disc/SLUS_203.88 ] || die "disc/SLUS_203.88 not found. This does not look like the Fatal Frame (US) disc."
GOT=$(sha1_of disc/SLUS_203.88)
if [ "$GOT" != "$SLUS_SHA1" ]; then
    die "disc/SLUS_203.88 has SHA1 $GOT, expected $SLUS_SHA1. This is not the US release (SLUS_203.88), or the dump is damaged. Only the US version works. If disc/ holds an older extraction, delete the folder disc/ and run again."
fi
echo "SLUS_203.88 SHA1 ok"

# ---------------------------------------------------------------- data tables
say "Data tables from your executable (Himuro parse_data.py)"
DATA=third_party/Himuro/config/us/include/data
if [ "$(find "$DATA" -name '*.h' 2>/dev/null | wc -l | tr -d ' ')" -gt 1000 ]; then
    echo "already done"
else
    cp disc/SLUS_203.88 third_party/Himuro/config/us/
    (cd third_party/Himuro && uv run --no-project --with pyelftools --with numpy --with tqdm --with 'pydantic>=2,<3' python tools/python/parse_data.py us)
fi

# ---------------------------------------------------------------- build
build_dir() {   # $1 build dir, $2 extra cmake options
    # shellcheck disable=SC2086
    cmake -S port -B "$1" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$ROOT/port/cmake/toolchain-3ds.cmake" -DPORT_BK=c3d -DPORT_EE_HEAP=ON -DPORT_LTO=ON $2 >/dev/null
    ninja -C "$1" zero3ds
}
say "Build: HOME-menu version (CIA)"
build_dir build/port/3ds-cia "-DPORT_CIA=ON -DPORT_CIA_DISC=$ROOT/disc"
CIA=build/port/3ds-cia/cia/zero3ds.cia
if [ ! -f "$CIA" ] || [ build/port/3ds-cia/zero3ds.elf -nt "$CIA" ]; then
    ninja -C build/port/3ds-cia cia
else
    echo "CIA is up to date"
fi
say "Build: plain .3dsx (Homebrew Launcher version)"
build_dir build/port/3ds-play ""
ls -l build/port/3ds-play/zero3ds.3dsx

# ---------------------------------------------------------------- movies
if [ "$MOVIES" = 1 ]; then
    say "Movies (slow the first time)"
    if [ -f build/movies/mvd/.complete ]; then
        echo "already done"
    else
        uv run python tools/movie/prepare_movies.py "$ISO" build/movies --variant mvd
        touch build/movies/mvd/.complete
    fi
fi

# ---------------------------------------------------------------- SD card folder
say "Assemble build/sdcard/"
SD=build/sdcard
mkdir -p "$SD/cias" "$SD/zero/disc" "$SD/zero/movie"
put() {   # hard link (no extra space), else copy; a finished copy is not repeated
    if [ -f "$2" ] && [ "$(size_of "$1")" = "$(size_of "$2")" ]; then return 0; fi
    rm -f "$2"
    ln "$1" "$2" 2>/dev/null || cp "$1" "$2"
}
rm -f "$SD/cias/zero3ds.cia"   # always the newest build: a rebuilt CIA can have the same size
put "$CIA" "$SD/cias/zero3ds.cia"
find disc \( -name MOVIE -o -name MOVIE2 \) -prune -o -type f -print | while IFS= read -r f; do
    d="$SD/zero/disc/${f#disc/}"
    mkdir -p "$(dirname "$d")"
    put "$f" "$d"
done
if [ "$MOVIES" = 1 ]; then
    for f in build/movies/mvd/*.zmv; do put "$f" "$SD/zero/movie/$(basename "$f")"; done
fi

cat <<EOF

Done. The SD card folder is:  $ROOT/$SD
(The plain Homebrew Launcher version is build/port/3ds-play/zero3ds.3dsx.)

Next steps
  1. Copy the CONTENTS of build/sdcard to the root of your 3DS SD card (FAT32).
  2. On the 3DS, install sdmc:/cias/zero3ds.cia with FBI (the console needs custom firmware).
  3. For sound, run DSP1 once from the Homebrew Launcher. It writes sdmc:/3ds/dspfirm.cdc.
  4. Start Fatal Frame from the HOME menu.
Do not share the .cia, the .3dsx or the SD card folder: they hold data from your disc.
EOF
if [ "$MOVIES" = 0 ]; then echo "Movies were skipped. Run again without --no-movies to add them."; fi
