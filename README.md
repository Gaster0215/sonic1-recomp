# Sonic 1 Recomp

A static recompiler and PC runtime for *Sonic the Hedgehog* (1991, Mega Drive, REV00) with uncapped frame rate, interpolated motion and any aspect ratio up to 32:9.

> **You must supply your own legally obtained ROM.** This repository contains no Sega game code, music or game data. The only Sega artwork is the ring sprites and icon in `launcher/`, used as fan-project decoration. The generated C code (which is derived from the ROM) must never be committed or distributed. The tool translates your ROM on your own machine at build time. This is an unofficial fan project, not affiliated with or endorsed by SEGA; "Sonic the Hedgehog" is a trademark of SEGA.

# Sonic the Hedgehog (1991) - static recompilation with uncapped FPS and any aspect ratio

A static recompiler (Motorola 68000 -> C) plus a small runtime (VDP, pad, timing, YM2612/PSG/Z80 audio, SDL2 window).
**No Sega data is included.** You supply your own ROM; it is translated on your machine at build time.

Supported ROM: Sonic the Hedgehog, Mega Drive, **REV00** (header `GM 00001009-00`, checksum `264A`, 512 KiB, `.bin`/`.md`/`.gen`).
Other revisions will translate but the widescreen hooks are disabled.

## Build (Windows)
Requirements: Python 3, CMake, a C compiler (MSVC or MinGW-w64) and the SDL2 development package.

    cmake -S . -B build -DS1_ROM=C:/path/to/Sonic1.bin -DCMAKE_PREFIX_PATH=C:/path/to/SDL2
    cmake --build build --config Release
    build/Release/sonic1.exe C:/path/to/Sonic1.bin

(Linux/macOS work the same way.) Translating and compiling takes about a minute.
Run the ROM through a zip if your upload/copy tool mangles binary files: it must be exactly 524,288 bytes.

## Options
    --fps N          cap the render rate (default 0 = unlimited)
    --vsync          sync to the monitor instead
    --aspect W:H     force an aspect ratio, e.g. 16:9 or 19.5:9 (default: follow the window, resize freely)
    --max-aspect W:H widest aspect to prepare level graphics for (default 32:9; 16:9 saves a little CPU)
    --no-interp      draw only the real 60 Hz frames (diagnostics)
    --scale N        starting window scale (default 3)
    --mute           no audio
    --fullscreen     (F11 toggles, Esc quits)

Controls: arrows = D-pad, Z = A, X = B, C = C, Enter = Start; game controllers are supported.

## How it works
* `tools/recomp.py` finds code by recursive descent from the vectors, jump-table heuristics, a gap scan and
  `tools/seeds_rev00.txt`, and emits one C function per 2 KiB of address space. If the game ever reaches code that
  was not translated it writes the address to `missing_pcs.txt`; append it to the seeds file and rebuild.
* **Uncapped FPS**: game logic still runs at the original 60 Hz (it is tied to the vertical interrupt). The
  renderer runs freely and interpolates scroll positions per line and object positions between logic ticks.
* **Any aspect ratio**: the picture is 224 px tall and as wide as the window needs, up to 796 px (32:9).
  The level drawing code is patched to use 1024 px wide tile planes, and object spawning/culling is widened,
  so 16:10, 16:9, 18:9, 19.5:9, 20:9, 21:9, 24:10 and 32:9 all show real level graphics. Press **A** in the game
  to cycle 4:3, 5:4, 1:1, 3:2, 16:10, 5:3, 16:9, 18:9, 19.5:9, 20:9, 21:9, 24:10, 32:9 (and back to auto).
  Ratios narrower than 10:7 (4:3, 5:4, 1:1) cannot show more of the level, so the 320x224 picture is stretched
  to the chosen shape, like a Mega Drive on a 4:3 TV. Screens other than levels (Sega logo, special stage, ...)
  stay 320 px wide in the middle.
  The tile-drawing and sprite-culling routines are patched (`tools/patches_rev00.txt`) so level data and objects
  exist beyond the original screen edges. The HUD sticks to the left edge.

## Known limitations
* **Sound is new and was only checked numerically** (no ears were available while writing it): YM2612 (no LFO, no SSG-EG,
  no CH3 special mode, no timers), SN76489 PSG, and the game's own Z80 DAC driver run on a small Z80 core.
  Tell me what sounds wrong. `--mute` disables audio.
* Only REV00. Not cycle-accurate; no save states.
* Interpolation snaps (no smoothing) when an object appears/disappears or teleports.
* At the extreme left/right ends of a level the extra width shows the backdrop colour.

## Special stage and sprite limit
The special stage is widened too: its rotating block grid is enlarged to fill the whole picture, up to 32:9, and its background wraps seamlessly. To draw the extra blocks the sprite limit is raised from 80 to 120 sprites when `--max-aspect` is wider than 16:10. Narrower `--max-aspect` values use less.

## Quick start (Windows)
1. Download `sonic1recomp_windows.zip` from the **Releases** page and extract it anywhere.
2. Double-click `Sonic1Launcher.exe`, press **Start**, and pick your own Sonic the Hedgehog (1991, REV00) ROM.

That is all: nothing to install or build by hand. The launcher does the rest.
- **Start** asks for your ROM the first time, then downloads what it needs into `deps\` (portable Python, a portable clang/mingw compiler and SDL2 - about 250 MB, once), translates your ROM and compiles `game\sonic1.exe`, then starts the game. Later starts go straight into the game; it rebuilds by itself if the ROM or the project sources change.
- **Settings** holds picture shape, widest shape, window size, frame limit, fullscreen, V-Sync and smooth motion (saved in `launcher.ini`).
- **Controllers:** any Xbox-style pad (XInput) or other game controller works in the menus - d-pad or stick to move, A/Start to select, B to go back. Keyboard and mouse still work.
- **Fullscreen:** press F11 or Alt+Enter (Esc leaves it), or use the maximize button; the picture scales to fit.
- **Rebuild** starts the setup again. Problems are written to `launcher.log`.
Needs Windows 10 or newer (it uses the built-in `tar.exe`) and an internet connection for the first run. Optional: put a pixel font at `launcher/assets/font.ttf` (the face name must be `Sonic Genesis/Mega Drive Font`, otherwise Consolas is used).

## Quick start (Linux / Steam Deck)
1. Download `Sonic1_Recomp-x86_64.AppImage` from the **Releases** page.
2. Make it executable (`chmod +x Sonic1_Recomp-x86_64.AppImage` or via Properties -> Permissions -> Executable) and open it.
3. Press **Start** and pick your own Sonic the Hedgehog (1991, REV00) ROM.

That is all: the launcher translates your ROM, compiles the game, and starts it automatically. Later starts go straight into the game, rebuilding only if the ROM or project sources change.
- **Requirements:** Python 3 and a C compiler (`gcc`), which most Linux systems already include.
- **Settings & Logs:** Saved in `launcher.ini` and `launcher.log` (same options, controller support, and `F11` / `Alt+Enter` fullscreen shortcuts as Windows).

Built with assistance from Claude.
