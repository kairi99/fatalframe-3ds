# Building and installing zero3ds

You need your own US disc dump of Fatal Frame (SLUS_203.88). Nothing from the game is in this repository.
The installer reads your disc image and builds everything on your own computer.

## Quick start

One command. It installs missing tools, builds the game, and makes the folder `build/sdcard/`.
It takes a while (about one minute to build and one minute for the movies on the test machine, a few times that on a slower PC; the first run also downloads tools). You need about 6 GB of free disk space (the disc image itself is not counted).
Run it again at any time: finished steps are skipped.

**Tested:** Debian Linux (the "nothing missing" path: all tools were already installed, the build, the CIA and the movie step ran end to end).
**Not tested:** macOS, Windows with WSL, other Linux distributions, and the installation of missing tools (apt, dnf, pacman, brew, devkitPro, uv). Those parts were written from the tools' documentation only. If one fails, use the manual steps below and open an issue.

### Linux

```
git clone --recurse-submodules https://github.com/kairi99/fatalframe-3ds.git
cd fatalframe-3ds
./install.sh "/path/to/Fatal Frame (USA).iso"
```

The script shows what is missing and asks once before it uses `sudo` (`--yes` skips the question). It never runs `sudo` when nothing is missing.
Options: `--yes`, `--no-movies` (skip the slow movie conversion; the game then has no movie scenes).
The path of the repository must not contain spaces. The disc path may.
Automatic installs: apt (Debian, Ubuntu), dnf, pacman. devkitPro is installed automatically on Debian and Ubuntu only. On Fedora and Arch the script stops and points you to the devkitPro page; install it, then run the script again.

### macOS

Install [Homebrew](https://brew.sh) first. Then:

```
git clone --recurse-submodules https://github.com/kairi99/fatalframe-3ds.git
cd fatalframe-3ds
./install.sh "/path/to/Fatal Frame (USA).iso"
```

The script uses `brew` for the tools and the official devkitPro package installer (it asks for your password). The banner tool is built from source on macOS; this needs Xcode command line tools and cmake 3.28 or newer.

### Windows

Windows uses WSL (Linux inside Windows). Open a Command Prompt as administrator and run `wsl --install -d Ubuntu`, restart the PC, and finish the Ubuntu setup (user name and password). Then download or clone this repository and double-click `install.bat`, or run:

```
install.bat C:\path\to\FatalFrame.iso
```

It checks WSL, runs `install.sh` inside Ubuntu, and prints the Windows path of the `build\sdcard` folder at the end. Keep the repository and the disc image on a normal drive (for example `C:\\fatalframe-3ds`), and the repository in a path without spaces. The build is slower than on Linux, because WSL works on the Windows drive.

### Put the game on the 3DS (HOME menu)

1. Copy the **contents** of `build/sdcard/` to the root of the SD card (FAT32). It holds `cias/zero3ds.cia`, `zero/disc/` and `zero/movie/`.
2. On the New 3DS, install `sdmc:/cias/zero3ds.cia` with FBI (custom firmware needed; homebrew CIAs need the Luma3DS signature patch).
3. Sound: run [DSP1](https://github.com/zoogie/DSP1) once from the Homebrew Launcher. It writes `sdmc:/3ds/dspfirm.cdc`. Never share this file.
4. Start Fatal Frame from the HOME menu. The first start takes a while.

The CIA needs no `run.txt`; it has the recommended settings built in. A `sdmc:/zero/run.txt`, if present, is used instead.
**Do not share the `.cia`.** It holds data and art taken from your disc (the banner, the icon and the jingle are made from your disc; the program embeds data from the game executable). The same is true for the `.3dsx` and for `build/sdcard/`.

The plain Homebrew Launcher version is built too: `build/port/3ds-play/zero3ds.3dsx` (see step 5 below for the SD card layout it needs).

---

# Manual steps (fallback)

Everything below is what `install.sh` does, one step at a time. Checked on Debian Linux.

## 1. Install the tools

1. [devkitPro](https://devkitpro.org/wiki/Getting_Started) with the pacman packages `3ds-dev` (devkitARM, libctru, citro3d, picasso, 3dsxtool, smdhtool). Default install path `/opt/devkitpro`.
   Then: `export DEVKITPRO=/opt/devkitpro` (add it to your shell profile).
2. `git`, `cmake` (3.20 or newer), `ninja`, `7z` (p7zip-full), `ffmpeg`.
3. [`uv`](https://docs.astral.sh/uv/) (runs all Python helpers; do not use bare `pip`).

You do not need the i386 or MIPS toolchains of Himuro; the 3DS build only uses Himuro's sources and one data-extraction script.

## 2. Get the sources

```
git clone --recurse-submodules https://github.com/kairi99/fatalframe-3ds.git
cd fatalframe-3ds
git -C third_party/Himuro apply ../../patches/himuro-port.patch
```

The submodule `third_party/Himuro` is the upstream decompilation (`https://github.com/Mikompilation/Himuro`). `patches/himuro-port.patch` holds the changes this port needs in it; apply it once, as in the command above (it fails if it was applied already).

## 3. Put your disc files next to the sources

Extract the whole ISO into `disc/` (git-ignored) in the repository root:

```
mkdir disc
7z x /path/to/your/FatalFrame.iso -odisc
sha1sum disc/SLUS_203.88        # expect 5ac4626e0d76218e977b01f4fae5948de9a1755e
```

Then give the decompilation the executable and let it extract the data tables the sources include:

```
cp disc/SLUS_203.88 third_party/Himuro/config/us/
cd third_party/Himuro
uv run --no-project --with pyelftools --with numpy --with tqdm --with 'pydantic>=2,<3' python tools/python/parse_data.py us
cd ../..
```

This creates `third_party/Himuro/config/us/include/data/*.h` (about 1560 files, game-derived, git-ignored).

## 4. Build

```
cmake -S port -B build/port/3ds-play -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/port/cmake/toolchain-3ds.cmake" \
  -DPORT_BK=c3d -DPORT_EE_HEAP=ON -DPORT_LTO=ON
ninja -C build/port/3ds-play zero3ds
```

Result: `build/port/3ds-play/zero3ds.3dsx` (a few MB). `-DPORT_EE_HEAP=ON` is the "heap variant" (the large emulated memory blocks are allocated at start instead of living in .bss), the one used for play.
Give `CMAKE_TOOLCHAIN_FILE` as an absolute path (a relative path does not work).

Do not share the `.3dsx`: it embeds data extracted from the game executable.

HOME-menu version (what `install.sh` builds): configure a second build directory with `-DPORT_CIA=ON -DPORT_CIA_DISC="$PWD/disc"`, then `ninja -C build/port/3ds-cia zero3ds cia`. Result: `build/port/3ds-cia/cia/zero3ds.cia`. `tools/3ds/banner/fetch.py` downloads makerom and bannertool (pinned versions, SHA-256 checked) into `build/tools`; on macOS it builds bannertool from source. Copy the `.cia` to `sdmc:/cias/` and install it with FBI.

## 5. Prepare the SD card (FAT32)

Final layout:

```
sdmc:/3ds/zero3ds/zero3ds.3dsx
sdmc:/3ds/dspfirm.cdc                  (sound, step 5b)
sdmc:/zero/run.txt                     (settings, step 5d)
sdmc:/zero/disc/...                    (game files, step 5a)
sdmc:/zero/movie/*.zmv                 (movies, step 5c)
sdmc:/zero/save/                       (created by the game)
```

a. Game files: copy every file in `disc/` except the folders `MOVIE` and `MOVIE2` to `sdmc:/zero/disc/`, names unchanged: `IMG_HD.BIN`, `IMG_BD.BIN` (about 1.1 GB), `SLUS_203.88`, `SYSTEM.CNF`, `IOPRP224.IMG` and every `*.IRX`. All are required.

b. Sound: dump the DSP firmware of your own console by running [DSP1](https://github.com/zoogie/DSP1) from the Homebrew Launcher. It writes `sdmc:/3ds/dspfirm.cdc`. Never share this file. Without it the game runs silent (the log says `NO AUDIO (dspfirm.cdc missing?)`).

c. Movies (optional; without them movie scenes are skipped or silent). Needs `ffmpeg` and `7z`. The output folder must be below `build/`:

```
uv run python tools/movie/prepare_movies.py /path/to/your/FatalFrame.iso build/movies --variant mvd
```

Copy `build/movies/mvd/*.zmv` to `sdmc:/zero/movie/`. (`--variant sw` makes MPEG-1 files for the software decoder; use `mvd` first.)

d. Settings: copy `docs/run.txt.example` to `sdmc:/zero/run.txt`. Without a run.txt the program shows a test menu (R = play with defaults).

e. Program: copy `build/port/3ds-play/zero3ds.3dsx` to `sdmc:/3ds/zero3ds/zero3ds.3dsx`.

## 6. Run

Start `zero3ds` from the Homebrew Launcher on a New 3DS. The first start takes a while (loading the game data).

### Controls

PS2 pad mapped by position:

| 3DS | PS2 |
|---|---|
| A (right) / B (bottom) / X (top) / Y (left) | Circle / Cross / Triangle / Square |
| L / R | L1 / R1 |
| ZL / ZR (New 3DS) | L2 / R2 |
| Circle pad / C-stick (New 3DS) | left stick / right stick |
| D-pad, START, SELECT | same |

- Leave the game: hold **L + R + START + SELECT** for one second. (HOME also closes the program.)
- Bottom screen map (`bmap=1`, on by default in the CIA): tap the bottom screen to switch the map between a dark and a bright look. (`bmaplog=1` in `run.txt` makes the tap switch to the log console instead; for developers.)
- Viewfinder: with `gyro=1` tilting the console aims the camera. Tuning keys: `gyro_sens`, `gyro_dead`, `gyro_invx`, `gyro_invy`, `gyro_axes` (see `port/platform/3ds/plat_3ds.c`).

### Saves

Saves are kept in `sdmc:/zero/save/`. To bring in a PS2 save (`.psu` export or a PCSX2 folder memory card):

```
uv run python tools/saves/psu_import.py /path/to/save.psu --out build/save
```

then copy the files from `build/save/` into `sdmc:/zero/save/`. The `.psu` reader follows the published format but has not been tested against a real export. Back up your SD card first.
`tools/3ds/card_unpack.py` goes the other way: it unpacks a `card_<tag>.bin` made by the debug key `cardcopy=1` into a plain folder (a developer tool, not needed to play).

## Sharing

Never share the `.cia`, the `.3dsx`, `build/sdcard/`, `disc/`, or `dspfirm.cdc`. They contain data from your disc or your console.

## Logs and crashes

Each run in play mode (`mode=play`, no `tag=`) writes `sdmc:/zero/zero3ds.log`. The three newest are kept: `zero3ds.log` (this run), `zero3ds_prev.log` and `zero3ds_prev2.log`.
The first lines show the build (git hash), the console model, the firmware and your settings. A clean exit ends with `zero3ds: session ended normally`; if the previous log lacks that line the next start says
`the previous session did not end normally`. `logsync=1` (set in `docs/run.txt.example`) flushes every line to the card, so the log survives a crash or a power-off.
If the program crashes on a console with Luma3DS, Luma saves a crash dump to `sdmc:/luma/dumps/arm11/*.dmp`; keep it for a bug report (see the README).

## Troubleshooting

- **Low memory (HOME-menu version)**: the first start after installing or after another program can get too little memory. The game then restarts itself once. If the low-memory message still shows, start the game again from HOME. If it keeps showing, turn the console off completely (hold POWER, Power off) and on, then start the game.
- **Nothing runs and the log says `LOW-MEMORY MODE`** (.3dsx version): the program got too little memory. Use the build from step 4 (heap variant) and start the Homebrew Launcher the way that gives applications the full memory (on a New 3DS the launcher started from a normal title/app, not from an applet). Logs are in `sdmc:/zero/`.
- **The Homebrew Launcher refuses or crashes on start** (older builds with `-DPORT_EE_HEAP=OFF` have a 57 MiB .bss): rebuild with `-DPORT_EE_HEAP=ON`.
- **No sound**: `sdmc:/3ds/dspfirm.cdc` is missing, or `audio=off` is set.
- **No movies / black screen in movie scenes**: `sdmc:/zero/movie/<NAME>.zmv` is missing. Try the other variant (`--variant sw`) or set `movie=sw` in run.txt.
- **Disc errors / hangs at start**: a file is missing in `sdmc:/zero/disc/` or its name changed; the SD card must be FAT32.
- **Slow**: expect 20-30 fps; fights and mirror rooms are slower. `rthread=1` and the other keys of `docs/run.txt.example` matter.
- **Build error `data/xxx.h: No such file`**: step 3 (parse_data.py) was not run.
