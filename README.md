# zero3ds

A fan-made native port of **Fatal Frame** (PS2, US release, SLUS_203.88) to the **New Nintendo 3DS**.

This is an unofficial project. It is not affiliated with, endorsed by or sponsored by Koei Tecmo, Nintendo or Sony.
**No game files are included in this repository, and none must ever be added.** You need your own legally
dumped copy of the US disc. The build and the install steps below read your own disc dump and create everything
game-derived on your own machine and SD card.

The game code is the community decompilation [Himuro](https://github.com/Mikompilation/Himuro) (Mikompilation, MIT),
compiled natively for the 3DS (ARM11). The PS2 hardware (VU0, VU1, GS, SPU2, IOP, memory card, DVD) is replaced by code in `port/`
that runs on the 3DS (citro3d for the picture, ndsp for the sound).

## Status

Honest summary: playable from the start up to the parts that were tested, at roughly 20-30 fps.
Fights and mirror rooms are slower. Not everything has been played through; expect bugs.

Features:
- Bottom screen shows the floor map; tap the bottom screen to switch the map between a dark and a bright look.
- Gyro aiming of the camera in the viewfinder (setting `gyro=1`).
- Movies (you convert them from your own disc, see the install guide).
- Saves on the SD card; PS2 save files (`.psu`, PCSX2 folder cards) can be imported (see the install guide, import is lightly tested).

## Requirements

- New Nintendo 3DS, New 3DS XL or New 2DS XL (the original 3DS is not supported).
- Custom firmware with the Homebrew Launcher.
- Your own dump of the US disc (SLUS_203.88) as an ISO or extracted files.
- A DSP firmware dump from your own console (`dspfirm.cdc`) for sound.
- A PC to build: Linux, macOS or Windows (with WSL). Only Debian Linux was tested; macOS and Windows are untested.

## Install

One command builds the game from your own disc dump and makes a folder for the SD card.
Linux and macOS:

```
git clone --recurse-submodules https://github.com/kairi99/fatalframe-3ds.git
cd fatalframe-3ds
./install.sh "/path/to/Fatal Frame (USA).iso"
```

Windows (needs WSL, `wsl --install -d Ubuntu`): double-click `install.bat`, or run `install.bat C:\path\to\FatalFrame.iso`.

The script installs missing tools (it asks once before it uses sudo), builds the HOME-menu CIA, converts the movies, and fills `build/sdcard/`.
Copy the contents of `build/sdcard/` to the root of the SD card, install `cias/zero3ds.cia` with FBI, dump `dspfirm.cdc` with DSP1 for sound, and start Fatal Frame from the HOME menu.
Only Debian Linux was tested. The macOS and Windows scripts are untested.
Details, the manual steps and troubleshooting: [docs/INSTALL.md](docs/INSTALL.md). A sample settings file for the Homebrew Launcher version is in [docs/run.txt.example](docs/run.txt.example).

Do not share the `.cia`: it holds data and art made from your disc.

## Reporting problems

Open an issue at https://github.com/kairi99/fatalframe-3ds/issues using the bug report template. Please include:

- Console model and firmware / Luma3DS version.
- The build: the git hash on the `zero3ds: build ...` line near the top of `sdmc:/zero/zero3ds.log`.
- The contents of your `sdmc:/zero/run.txt`.
- What happened and what was on screen, and the steps to repeat it.
- `sdmc:/zero/zero3ds.log` and `sdmc:/zero/zero3ds_prev.log` (zip them; GitHub accepts `.zip` and `.txt`).
- After a crash: any `sdmc:/luma/dumps/arm11/*.dmp` from that time.
- A screenshot or photo of the crash screen. The Rosalina menu (L + Down + Select) can take a screenshot if it still works; otherwise photograph the screen.

Never attach game files, `dspfirm.cdc`, or save files you do not want public.

## Credits

- [Mikompilation/Himuro](https://github.com/Mikompilation/Himuro): the decompilation of the game (MIT). Included as the submodule `third_party/Himuro`.
- [devkitPro](https://devkitpro.org/) (devkitARM, libctru, citro3d, picasso).
- [PL_MPEG](https://github.com/phoboslab/pl_mpeg) by Dominic Szablewski (MIT): software MPEG-1 decoder, `port/platform/3ds/pl_mpeg.h`.

## Legal notice

"Fatal Frame" / "Zero" and all related names are trademarks of their owners. This repository contains no data or
assets from the disc (no textures, models, audio, movies or tables). The game's logic comes from the community
decompilation Himuro (the submodule `third_party/Himuro`, upstream plus `patches/himuro-port.patch`), which is reconstructed source code of the game's own program;
this project adds the platform layer (graphics, sound, input, saves) and tools. The build extracts data tables from your own
executable. Do not share what you build or put on the SD card: the `.cia` and the `.3dsx` embed data extracted from the game executable (and art from the disc),
and `sdmc:/zero/` holds game data. Use it only with a game you own.

## Licence

MIT, see [LICENSE](LICENSE). The Himuro submodule is MIT (Mikompilation); `patches/himuro-port.patch` is a patch against it
and is under the same licence. Third-party files (`port/platform/3ds/pl_mpeg.h`, MIT) keep their own licence.
