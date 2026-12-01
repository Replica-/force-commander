# Force Commander wrapper

A portable launcher for **Star Wars: Force Commander** (v1.1). You need your own copy of
the game; nothing from it is included here.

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
battlefield at the sides, with correct proportions, mouse picking and culling. The HUD and
menus are stretched across the screen (`Hud=stretch`, the default), which keeps mouse clicks
exact everywhere. `Hud=center` shows them as a centred 4:3 panel instead, but the game has a
single cursor position for HUD and world, so clicks on the world drift towards the sides and
the cursor can't reach the outer strips.

It needs `fcfix.dll` next to the launcher and a dgVoodoo renderer. The game still renders
its own resolution (640x480 menus); dgVoodoo stretches the frame to the screen, and
`fcfix.dll` widens the engine's camera to match. The launcher sets dgVoodoo's scaling to
`stretched` automatically while widescreen is on.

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

While the game window is active it captures the mouse (as the original did); use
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
