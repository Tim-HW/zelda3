# Zelda3

A reimplementation of Zelda 3.

Our discord server is: https://discord.gg/AJJbJAzNNJ

## About

This is a reverse engineered clone of Zelda 3 - A Link to the Past.

It's around 70-80kLOC of C code, and reimplements all parts of the original game. The game is playable from start to end.

You need a copy of the ROM to extract game resources (levels, images). Then once that's done, the ROM is no longer needed.

It uses the PPU and DSP implementation from [LakeSnes](https://github.com/elzo-d/LakeSnes), but with lots of speed optimizations.
Additionally, it can be configured to also run the original machine code side by side. Then the RAM state is compared after each frame, to verify that the C implementation is correct.

I got much assistance from spannerism's Zelda 3 JP disassembly and the other ones that documented loads of function names and variables.

## Additional features

A bunch of features have been added that are not supported by the original game. Some of them are: basic widescreen, shaders, 240 vertical res, hi-res mode7 map, MSU-1 audio, item switching, and over 30 bugfixes.

## 2.5D renderer (this fork)

An optional output method that draws the overworld and dungeons as a tilted, lit diorama in the
style of HD-2D games: raised cliffs and walls, upright sprites, torch and lamp light, contact
shadows, animated water and depth-of-field blur. Menus, the world map and other screens fall back
to the normal flat picture; switching tilts the camera up from, or back down to, the flat view.

To use it, set this in `zelda3.ini`:

```
[Graphics]
OutputMethod = OpenGL-2.5D
Tilt = 35           # camera tilt in degrees, 1-60
DepthOfField = 40   # blur away from Link, 0 = off, 100 = strong
```

Press **G** in game to switch between 2.5D and flat, **Shift+G** to step the tilt
through 15, 25, 35, 45 and 55 degrees, and **Ctrl+G** to step the blur. Tilt and blur
changes are saved back to your ini file. Setting `ExtendedAspectRatio` as well fills
more of the tilted view. It needs OpenGL 3.3.

It is a renderer only and does not change gameplay. It reads the emulated PPU output, the tile
attributes and the game RAM each frame, and builds the 3D scene from those. Heights come from a
heuristic, so some unusual layouts can look odd.

No game data is included. As with the rest of this project, you supply your own ROM and the
graphics are extracted from it on your machine.

**Checking renderer changes.** Both scripts build the code in a temp dir and run the reference
saves headless (no window, Mesa software GL); they need `zelda3_assets.dat` from `make`.
`python3 other/check_25d_state.py` checks that 2.5D never changes game state.
`python3 other/compare_25d.py [--base REV]` shows what a change did to the picture: per save it
prints how many height cells and pixels differ from `REV` (default `HEAD`) and writes
base | new | diff images with an `index.html` to a temp dir. Add `--expect-same` to fail on
any difference, for refactors. Besides the saves it checks three dark rooms, reached by playing
a save's replay: `SAVE@FRAME` picks a drawn frame of it (replays play in turbo, drawing one
frame in 128). `make test` runs the unit tests for the height solver
(`tests/test_height25d.c`); they need no ROM.

## Building

You must self-build for now. Steps for 64-bit Windows:<br>
(0) Download [Python](https://www.python.org/ftp/python/3.11.4/python-3.11.4-amd64.exe) and install with "Add to PATH" checked<br>
(1) Click the green button "Code > Download ZIP" on the github page and extract the ZIP<br>
(2) Place your USA rom named zelda3.sfc in that folder<br>
(3) Download [TCC](https://github.com/FitzRoyX/tinycc/releases/download/tcc_20230519/tcc_20230519.zip) and [SDL2](https://github.com/libsdl-org/SDL/releases/download/release-2.28.2/SDL2-devel-2.28.2-VC.zip) and extract each ZIP into the "third-party" subfolder<br>
(4) Double-click "get_python_libs.bat" in the main dir.<br>
(5) Double-click "extract_assets.bat" in the main dir. This will create zelda3_assets.dat.<br>
(6) Double-click "run_with_tcc.bat" in the main dir. This will create zelda3.exe and run it.<br>
(7) Configure with zelda3.ini in a text editor like notepad++<br>

For other platforms and compilers, see: https://github.com/snesrev/zelda3/blob/main/BUILDING.md

## Usage and controls

The game supports snapshots. The joypad input history is also saved in the snapshot. It's thus possible to replay a playthrough in turbo mode to verify that the game behaves correctly.

The game is run with `./zelda3` and takes an optional path to the ROM-file, which will verify for each frame that the C code matches the original behavior.

| Button | Key         |
| ------ | ----------- |
| Up     | Up arrow    |
| Down   | Down arrow  |
| Left   | Left arrow  |
| Right  | Right arrow |
| Start  | Enter       |
| Select | Right shift |
| A      | X           |
| B      | Z           |
| X      | S           |
| Y      | A           |
| L      | C           |
| R      | V           |

The keys can be reconfigured in zelda3.ini

Additionally, the following commands are available:

| Key | Action                |
| --- | --------------------- |
| Tab | Turbo mode |
| W   | Fill health/magic     |
| Shift+W   | Fill rupees/bombs/arrows     |
| Ctrl+E | Reset            |
| P   | Pause (with dim)                |
| Shift+P   | Pause (without dim)                |
| Ctrl+Up   | Increase window size                |
| Ctrl+Down   | Decrease window size                |
| T   | Toggle replay turbo mode  |
| O   | Set dungeon key to 1  |
| K   | Clear all input history from the joypad log  |
| L   | Stop replaying a shapshot  |
| R   | Toggle between fast and slow renderer |
| F   | Display renderer performance |
| F1-F10 | Load snapshot      |
| Alt+Enter | Toggle Fullscreen     |
| Shift+F1-F10 | Save snapshot |
| Ctrl+F1-F10 | Replay the snapshot |
| 1-9 | Load a dungeons playthrough snapshot |
| Ctrl+1-9 | Run a dungeons playthrough in turbo mode |


## License

This project is licensed under the MIT license. See 'LICENSE.txt' for details.
