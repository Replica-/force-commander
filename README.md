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

## Build

Needs Visual Studio 2022 (or Build Tools) with the C++ workload, which includes CMake and Ninja.

```
build.bat            :: builds build\FCLauncher.exe (32-bit Release)
build.bat install    :: also copies it into game\ (a local, git-ignored test copy of the game)
```

Open `forcecommander.code-workspace` in VS Code for the project plus the original install.

See [docs/PLAN.md](docs/PLAN.md) for what's next.
