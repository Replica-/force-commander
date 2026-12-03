# Force Commander wrapper

A portable launcher for **Star Wars: Force Commander** (v1.1). You need your own copy of
the game; nothing from it is included here.

## Features

- **Runs from any folder**: fixes the hard-coded `C:\GAMES` paths and the CD check every launch.
- **Settings window**: pick the renderer and graphics options, then Play (or `--play` for shortcuts).
- **True widescreen** (16:9, 16:10, 21:9, auto): "hor+" view that shows more of the battlefield,
  with correct proportions, mouse picking and culling.
- **Compact HUD**: menus at their true 4:3 shape; in missions the HUD sits in the bottom
  corners and the battlefield fills the screen. Mission pop-ups stay 4:3 and clickable.
- **Smooth camera**: the camera moves every frame instead of 64 steps a second.
- **Responsive camera**: the mission camera reacts about 125 ms sooner.
- **Faster menu animations** (1-4x) without speeding up the game itself.
- **Unexplored terrain** shown dimmed instead of solid black (brightness adjustable).
- **Window handling**: Alt+Enter between borderless full screen and a resizable window;
  pauses completely in the background; no more CPU spin when "losing" full screen.
- **Free mouse cursor**: move the mouse out of the game window freely.
- **Music fix**: the menu music no longer repeats a fragment endlessly.
- **Performance options**: game threads on one core, low-latency mode, vsync on/off.
- **Texture replacement**: dump the game's textures, then load edited or AI-upscaled ones.
- **Headless test tools**: run and screenshot the game on a hidden desktop.

## Use

1. Build (below) or grab `FCLauncher.exe`.
2. Put `FCLauncher.exe` in the Force Commander folder (the one with `Resource\focom.exe`).
   Or put it anywhere and set `GamePath` in `fclauncher.ini`.
3. Run it. A settings window opens: pick the renderer and graphics options, then **Play**.
   Settings are saved to `fclauncher.ini` next to the launcher (commented, safe to hand-edit).

To skip the window (for shortcuts or Steam), use `FCLauncher.exe --play`.

Each launch, the launcher:

- rewrites `Resource\Focom.ini` from a one-time backup (`Focom.ini.orig`) so every path
  points at wherever the game lives now, and points the CD check at the game folder;
- installs the renderer named in `[Renderer] Name` from `renderers\<name>\`
  (`legacy` = the wrapper DLLs your install came with, saved on first run; `native` = none);
- applies `[dgVoodoo.<Section>]` settings from `fclauncher.ini` to `dgVoodoo.conf`;
- starts the game with the CPU affinity from `AffinityMask` (default: first core only).

Options: `--play` (no window), `--no-launch` (prepare files only, no window),
`--renderer=<name>` (this run only), `--wait` (with `--play`, wait for the game to exit).
Everything it does is written to `fclauncher.log`.

### Widescreen

Set **Widescreen** in the launcher window (or `[Widescreen] Aspect=` in `fclauncher.ini`)
to `auto`, `16:9`, `16:10` or `21:9`. This is a true "hor+" widescreen: you see more of the
battlefield at the sides, with correct proportions, mouse picking and culling. Menus and the
mission HUD keep their true shape (see "Compact HUD" below).

It needs `fcfix.dll` next to the launcher and a dgVoodoo renderer. The game still renders
its own resolution (640x480 menus); dgVoodoo stretches the frame to the screen, and
`fcfix.dll` widens the engine's camera to match. The launcher sets dgVoodoo's scaling to
`stretched` automatically while widescreen is on.

### Compact HUD (widescreen)

`[Widescreen] Hud=compact` (the default; needs the free cursor):

- **Menus** are drawn at their true 4:3 shape in the middle of the screen.
- **Missions**: the battlefield fills the whole screen, and the HUD is cut into two blocks
  drawn at their true shape in the bottom corners: radar and unit info on the left, command
  bar and unit list on the right (with the MAP/SCORE tabs and tooltips). `HudScale`
  (0.3-1, default 0.75) sets their size.
- Clicks work everywhere: on a HUD block the cursor is mapped back to where that part of
  the HUD was originally, and on the battlefield to the game's own view (fcfix stretches
  the area above the original HUD band to the full height and enlarges the camera's
  vertical view to match, so nothing looks squashed).

- **Mission pop-ups** (objectives, pause frame, slide-in panels) are drawn like the menus: as
  a centred 4:3 picture at their true shape over the battlefield, with clicks mapped to it.

`Hud=center` draws all 2D as a centred 4:3 panel instead (battlefield clicks drift at the
sides); it is also used when the free cursor is off. (The old stretched HUD is gone.)

### Smooth camera

The original game moves its camera only when Windows' coarse millisecond clock ticks over
(every ~15.6 ms), so the camera moved in 64 steps a second however fast the game drew. On a
high-refresh monitor that looks like stutter. `fcfix.dll` gives the game a precise clock, so
the camera moves on every frame, at exactly the original speed.

**Responsive camera** (`[Display] ResponsiveCamera=true`): the mission camera is run by the
game's scripts in its ~8 Hz simulation tick, and the original draws it sliding between the
two *previous* positions it worked out, so it lags about two ticks (~250 ms) behind. `fcfix`
draws it sliding toward the newest one instead: same path and speed, one tick (~125 ms) sooner.
Measured holding W: moving after 0.1 s instead of 0.2 s, settled 0.2 s after release instead
of 0.35 s. The rest of the speed-up and the small bounce when you stop are the game's own
camera script.

### Faster menus

`[Display] MenuSpeed=2` (launcher: "Menu animations"): outside missions the game's clocks and
its timer run this many times faster for the game's own code, so menu panels slide and open
faster (1 = original, up to 4). Music, sound effects, movies and missions keep their normal
speed. Headless tests use 1 unless `FCFIX_MENU_SPEED` is set.

### Unexplored terrain

The original draws land nobody has explored yet as solid black. `[Display] RevealTerrain=0.5`
(launcher: "Unexplored terrain") draws it lit by the scene's ambient light only, so the land
shows but is clearly darker than what your units have seen. Enemy units and the radar's fog
of war are unchanged. 0 = black (original); higher values = brighter.

### Window, full screen and pausing

With `fcfix.dll` and a dgVoodoo renderer, the game runs in a window that `fcfix` manages
(`[Display] ManageWindow=true`):

- **Alt+Enter** switches between borderless full screen and a normal Windows window.
  The window can be moved, resized (it keeps the picture's shape), minimised and snapped;
  maximising it goes to full screen. "Start full screen" picks the starting mode.
- **Pause in background** (`[Display] PauseInBackground=true`): when you switch away, the
  game freezes completely (its loop, clocks and timers stop and its sound is muted) and
  carries on exactly where it was when you come back.
- The game no longer stalls and hogs the CPU when it thinks it lost full-screen mode.

- **Free mouse cursor** (`[Display] FreeCursor=true`): the game's cursor follows the
  Windows cursor, so in a window you can just move the mouse out of the game (it stops
  edge-scrolling while the cursor is outside). In full screen the cursor stays on the game's
  monitor. With `FreeCursor=false` the game captures the mouse as the original did; use
  Alt+Tab or the Windows key to get out.

### Performance and input lag

`[Performance]` in `fclauncher.ini` (also in the launcher window):

- `GameThreadsOnOneCore=true`: instead of pinning the whole game to one CPU core, only the
  game's own threads stay on `AffinityMask`; dgVoodoo, the graphics driver and Windows audio
  use the other cores. Measured headless: ~5-10% more throughput and fewer menu hitches.
- `LowLatency=true`: dgVoodoo's Direct3D 11 device queues at most one frame and its swap
  chain uses the modern flip model (no extra compositor copy). This trades raw uncapped
  frame rate for less input lag, typically 1-2 frames instead of 3-4.
- `VSync=true`: frame rate locked to the monitor. `false`: uncapped, tearing allowed.

Measure with `tools\bench.ps1` (headless, uncapped, nothing on screen).

### Texture replacement

`fcfix.dll` can swap the game's textures for your own (`[Textures]` in `fclauncher.ini`):

1. Set `Dump=true` and play: every texture the game loads is saved once to
   `textures\dump\<W>x<H>_<hash>.png` (W x H = original size, hash = its exact contents).
2. Put edited or upscaled copies, with the same file name, in `textures\`. They can be any
   size (texture coordinates are relative); alpha is kept and mipmaps are built on load.
3. `Replace=true` (the default) uses them. Set `Dump=false` again for normal play.

`tools\upscale-textures.ps1` upscales the whole dump 4x with Real-ESRGAN
(`realesrgan-ncnn-vulkan`), tiling each texture 3x3 first so terrain still joins up.
The hash covers the texture's pixels, so a replacement only applies to that exact texture;
textures that only appear in later missions need dumping there first.

### Music

The game's music engine (iMUSE) streams into a very small looping sound buffer (under half
a second). If its thread is held up, the last fragment repeats over and over. `fcfix.dll`
gives that thread high priority, stops the music cleanly while the game is paused, and
writes `Music: feed stalled ...` to `fcfix.log` if it ever falls behind.

### fcfix.dll

`fcfix.dll` is loaded into the game by the launcher (`[Mod] Load=1`). It's built from
[src/fcfix/fcfix.cpp](src/fcfix/fcfix.cpp) and only patches the exact `focom.exe` 1.1 build
it knows (checked at startup). It logs to `fcfix.log` next to the launcher.

### Headless testing

Nothing appears on screen and the game is muted: it runs windowed on a hidden desktop.

```
tools\headless-test.ps1 -Seconds 50 -Shots t12000,t47000 -InputScript (Get-Content tools\nav-desert-training.txt) -Aspect 16:9
```

- `-Shots`: screenshots by frame number, or `t<ms>` after the game window appears
  (saved as PNGs in `build\shots`; with `-Aspect` they are stretched as the screen would show them)
- `-InputScript`: `<ms>:key=<vk>`, `<ms>:click`, `<ms>:move=<dx>/<dy>` steps.
  [tools/nav-desert-training.txt](tools/nav-desert-training.txt) clicks from the main menu
  into the first campaign mission (using the first player profile).
- `tools\mission-test.ps1 -Extra '<steps>' -Shots t50000`: the same route with retries; it
  checks the screenshot for the mission HUD. The route leaves the cursor near (180,146) in
  game coordinates; one mouse unit is about 0.85 pixels.
- The launcher equivalents are `--headless --seconds= --shots= --input= --aspect= --size=`.
  `--ui-screenshot=<file.bmp>` renders the settings window off-screen to a file.

### Adding a renderer

Make a folder under `renderers\` and drop the DLLs in, for example the x86 files from a
current dgVoodoo2 release (`DDraw.dll`, `D3DImm.dll`, plus a text `dgVoodoo.conf`). Only
known renderer file names are accepted; see `kManagedFiles` in
[src/launcher/core.cpp](src/launcher/core.cpp). New folders show up in the window's
Renderer list.

## Code

- [src/launcher/core.cpp](src/launcher/core.cpp): path rewriting, renderers, dgVoodoo settings, starting the game
- [src/launcher/gui.cpp](src/launcher/gui.cpp): the settings window (plain Win32)
- [src/launcher/main.cpp](src/launcher/main.cpp): command line
- [src/fcfix/fcfix.cpp](src/fcfix/fcfix.cpp): the in-game DLL (widescreen, headless support, diagnostics)
- [tools/](tools): headless test runner and screenshot helpers

## Build

Needs Visual Studio 2022 (or Build Tools) with the C++ workload, which includes CMake and Ninja.

```
build.bat            :: builds build\FCLauncher.exe (32-bit Release)
build.bat install    :: also copies it into game\ (a local, git-ignored test copy of the game)
```

Open `forcecommander.code-workspace` in VS Code for the project plus the original install.

See [docs/PLAN.md](docs/PLAN.md) for what's next.
