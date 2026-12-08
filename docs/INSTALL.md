# Building and installing zero3ds

Everything here was checked on Debian Linux. Other Linux distributions should work but are untested.
Windows through WSL and macOS are untested. You need your own US disc dump of Fatal Frame (SLUS_203.88). Nothing from the game is in this repository.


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
  -DPORT_BK=c3d -DPORT_EE_HEAP=ON
ninja -C build/port/3ds-play zero3ds
```

Result: `build/port/3ds-play/zero3ds.3dsx` (a few MB). `-DPORT_EE_HEAP=ON` is the "heap variant" (the large emulated memory blocks are allocated at start instead of living in .bss), the one used for play.
Give `CMAKE_TOOLCHAIN_FILE` as an absolute path (a relative path does not work).

Do not share the `.3dsx`: it embeds data extracted from the game executable.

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
- Bottom screen map (`bmap=1`): tap the bottom screen to switch between the map and the log console.
- Viewfinder: with `gyro=1` tilting the console aims the camera. Tuning keys: `gyro_sens`, `gyro_dead`, `gyro_invx`, `gyro_invy`, `gyro_axes` (see `port/platform/3ds/plat_3ds.c`).
- Holding L + R + SELECT for half a second, or touching the bottom screen, writes a draw-list dump request into the log (a debugging aid, harmless).

### Saves

Saves are kept in `sdmc:/zero/save/`. To bring in a PS2 save (`.psu` export or a PCSX2 folder memory card):

```
uv run python tools/saves/psu_import.py /path/to/save.psu --out build/save
```

then copy the files from `build/save/` into `sdmc:/zero/save/`. The `.psu` reader follows the published format but has not been tested against a real export. Back up your SD card first.
`tools/3ds/card_unpack.py` goes the other way: it unpacks a `card_<tag>.bin` made by the debug key `cardcopy=1` into a plain folder (a developer tool, not needed to play).

## Logs and crashes

Each run in play mode (`mode=play`, no `tag=`) writes `sdmc:/zero/zero3ds.log`. The three newest are kept: `zero3ds.log` (this run), `zero3ds_prev.log` and `zero3ds_prev2.log`.
The first lines show the build (git hash), the console model, the firmware and your settings. A clean exit ends with `zero3ds: session ended normally`; if the previous log lacks that line the next start says
`the previous session did not end normally`. `logsync=1` (set in `docs/run.txt.example`) flushes every line to the card, so the log survives a crash or a power-off.
If the program crashes on a console with Luma3DS, Luma saves a crash dump to `sdmc:/luma/dumps/arm11/*.dmp`; keep it for a bug report (see the README).

## Troubleshooting

- **Nothing runs and the log says `LOW-MEMORY MODE`**: the program got too little memory. Use the build from step 4 (heap variant) and start the Homebrew Launcher the way that gives applications the full memory (on a New 3DS the launcher started from a normal title/app, not from an applet). Logs are in `sdmc:/zero/`.
- **The Homebrew Launcher refuses or crashes on start** (older builds with `-DPORT_EE_HEAP=OFF` have a 57 MiB .bss): rebuild with `-DPORT_EE_HEAP=ON`.
- **No sound**: `sdmc:/3ds/dspfirm.cdc` is missing, or `audio=off` is set.
- **No movies / black screen in movie scenes**: `sdmc:/zero/movie/<NAME>.zmv` is missing. Try the other variant (`--variant sw`) or set `movie=sw` in run.txt.
- **Disc errors / hangs at start**: a file is missing in `sdmc:/zero/disc/` or its name changed; the SD card must be FAT32.
- **Slow**: expect 20-30 fps; fights and mirror rooms are slower. `rthread=1` and the other keys of `docs/run.txt.example` matter.
- **Build error `data/xxx.h: No such file`**: step 3 (parse_data.py) was not run.
