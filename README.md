# Warblade for 3DS

[Warblade](https://en.wikipedia.org/wiki/Warblade) 1.34 by Edgar M. Vigdal, running natively on the
New Nintendo 3DS / New 2DS XL. Built on [WarbladeSR](https://github.com/bbepis/WarbladeSR), the
decompilation of Warblade 1.34 by bbepis, with a 3DS platform layer in place of SDL.

**No game files are included.** You need your own copy of Warblade 1.34's `data` folder.

Needs a **New** 3DS family console: New 3DS, New 3DS XL or New 2DS XL. Made and tested
on a New 2DS XL with Luma3DS. The original 3DS / 3DS XL / 2DS have about half the memory and a
slower processor: Warblade shows a message there (hold L while starting it to try anyway).

**Crash or "needs a New 3DS" message on a New 3DS?** In the Luma3DS settings (hold SELECT while
powering on), set **New 3DS CPU** to **Clock+L2**. With it off, some setups start Warblade with
the original 3DS memory (64 MB) even though it asks for the New 3DS amount (124 MB).

## Download
> [!IMPORTANT]
> **Luma3DS: set "New 3DS CPU" to "Clock+L2"** (hold SELECT while powering on, change the option,
> press START). With it off, some setups give Warblade only the original 3DS memory and it
> crashes at start or shows a "needs a New 3DS" message.

**[Download the latest release](https://github.com/szmngl/Warblade3DS/releases/latest)**: `warblade.cia` (install with FBI,
appears on the HOME Menu) or `warblade.3dsx` (Homebrew Launcher, goes in `sdmc:/3ds/`).

Or install straight from the 3DS: open FBI -> *Remote Install* -> *Scan QR Code* and scan this:

<img src="docs/qr-cia.png" alt="QR code: latest warblade.cia" width="200">

## Install
1. Install `warblade.cia` with FBI (or the QR code above). It appears on the HOME Menu.
   Homebrew Launcher instead: put `warblade.3dsx` in `sdmc:/3ds/`.
2. Copy your game's `data` folder to `sdmc:/3ds/warblade/data/`:
   - `warblade.pac`
   - `samples/` (sounds and voices)
   - `music/`: the tracker modules (`.mus`) and their MP3 versions. Settings -> Music picks
     MOD (the modules) or MP3; a song whose `.mus` is missing plays its `.mp3`.
3. Sound needs the DSP firmware dump: Rosalina menu (L + Down + SELECT) -> Miscellaneous options
   -> Dump DSP firmware. It creates `sdmc:/3ds/dspfirm.cdc`.
4. The first start converts every picture and sound for the 3DS (progress bars, a few minutes).
   Later starts take about 15-20 seconds to the title screen.

Installing a newer `.cia` over an older one keeps settings, profiles and converted files.

## Controls
| Button | Action |
| --- | --- |
| D-pad / Circle Pad | move |
| A | fire / OK |
| B | rocket; in the shop: leave the shop; in the "QUIT GAME?" window: continue game |
| X | space; reopens the keyboard in text fields |
| Y | tab |
| START | back / menu (Esc) |
| SELECT | pause |
| Touch screen | mouse (menus, shop, Memory Station...) |
| L + X | shop: save and quit (F1) |
| R + X | shop: save, back to the menu (F2) |
| ZL | settings panel (see below) |
| ZR | trainer (cheats) |
| L + R | debug info: log and speed |
| R + SELECT | picture: full width / 4:3 |
| HOME | HOME Menu; the game can be resumed or closed from there |

## Settings panel (bottom screen)
Opens with **ZL**, or with a **tap on the bottom screen while it is dark** (during play). On menus
the bottom screen shows the game for touch, so taps go to the game there: use ZL. It closes by
itself after 12 seconds unused.

- Header: time and battery.
- **Debug info**: the log and speed numbers on/off.
- **Trainer**: money, lives, weapons, shield, invincibility and more.
- **Picture**: full width or 4:3.
- **Flip picture**: normal or upside down.
- **Bottom screen**: automatic (shows the game where touch is useful, dark otherwise, to save
  battery), always on, or off.
- **Close**.

## Settings
There is no "presets" window. A new install starts with the "Very powerful PC" preset, but with
bullet intensity Normal and explosion sparks at the lowest value (10): about 60 fps nearly always.
Settings and profiles copied from a PC get the same two changes once. Anything changed on the 3DS
afterwards is kept. Settings are also saved when HOME or sleep takes over, so closing the game
from the HOME Menu keeps them.

Profiles from the PC (Warblade 1.34 or WarbladeSR): copy the contents of the PC's `warblade`
folder (WarbladeSR keeps it in Documents) into `sdmc:/3ds/warblade/warblade/`.

## Files on the SD card (`sdmc:/3ds/warblade/`)
- `data/`: your game files (see Install).
- `warblade/`: settings (`WarBlade.inf`), profiles, saved games, high scores.
- `cache.pak`: converted pictures and sounds. Delete it to convert everything again.
- `display.cfg`: picture and bottom screen settings.
- `trace.log`, `trace-previous.log`: what happened around HOME, sleep and closing.

## Differences from WarbladeSR's code
Fixes that matter on any platform built with GCC or from the SR1 code:
- After level 100 the game goes on with level 1's layout (harder each round), as the original
  does. SR1 lost the brackets of `(g_curLevelNum - 1) % 100 + 1` in `LoadLevelData`, so level 101
  replayed level 100 forever.
- `globals.c` is compiled with `-fno-toplevel-reorder -fno-common`: some original code reads or
  writes past the end of one table into the next global (explosion pictures, the pan table, the
  Memory Station weights). GCC otherwise reverses the order of the globals and those accesses hit
  unrelated variables (a crash on the level "Deja vu").
- `g_shipDefs` is a real 10-entry array and `g_bonusTally` has room for both players.

Other changes are marked "3DS port" in the code: file paths, and the trainer
(`game/src/core/trainer.c`).

## Building
GitHub Actions builds everything on each push (`.github/workflows/build.yml`); running it by
hand with a version in `release` (or publishing a Release) puts the `.cia` and `.3dsx` on the
Releases page (notes: `.github/release-notes.md`). Locally, with
devkitARM, libctru, citro2d, citro3d and 3ds-zlib installed:

```
make            # warblade.3dsx
make warblade-barebones.cia     # needs makerom and bannertool in PATH
```

Optional, for your own build only: put your game's `data` folder in `gamedata/data/` and `make
warblade.cia` packs it inside the `.cia` (files on the SD card still override it). Your own banner
can go in `gamedata/meta/` (`banner.png` 256x128, `banner.wav`, `icon.png` 48x48);
`tools/make_banner.py` builds a banner from the title pictures in your `warblade.pac`. `gamedata/`
is ignored by git: never commit game files.

## Code layout
- `game/`: the WarbladeSR game code.
- `port/`: the 3DS platform layer: `n3ds.c` (graphics, input, files, settings panel),
  `n3ds_audio.c` (sound), `filecache.c` (converted-files cache), `picture.c`, `snd_decode.c`
  (MP3, OGG and tracker music), `libxmp/` (the tracker player),
  `compat.c` / `compat.h` (MSVC runtime functions).
- `meta/`: `.cia` settings (`app.rsf`), boot logo, generic banner, icon and banner sound.

## Credits
- Warblade: Edgar M. Vigdal.
- [WarbladeSR](https://github.com/bbepis/WarbladeSR) decompilation: bbepis (game/ is used with
  his permission).
- [devkitPro](https://devkitpro.org/) (devkitARM, libctru, citro2d, citro3d).
- [dr_mp3](https://github.com/mackron/dr_libs) (David Reid), [stb_image and stb_vorbis](https://github.com/nothings/stb)
  (Sean Barrett).
- [libxmp](https://github.com/libxmp/libxmp) 4.6.3 (Claudio Matsuoka, Hipolito Carraro Jr and
  contributors; MIT, `port/libxmp/COPYING`), for the tracker music.
- `meta/app.rsf` and the boot logo from [Steveice10/buildtools](https://github.com/Steveice10/buildtools);
  makerom from [3DSGuy/Project_CTR](https://github.com/3DSGuy/Project_CTR); bannertool.

## Licence
- `port/` (the 3DS code): MIT, see `port/LICENSE`. `port/libxmp`, dr_mp3 and stb keep their own
  licences.
- `game/`: from the WarbladeSR decompilation, used with bbepis's permission; it is not covered by
  the MIT licence.
- Warblade itself and its data belong to their owners and are not included: use your own copy.
