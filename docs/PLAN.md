# Wrapper plan

## What's wrong today

1. **Not portable.** `Focom.ini` hardcodes `C:\GAMES\ForceCommander` and expects the CD in `D:\`.
2. **Rendering stack is stale and mixed.** The dgVoodoo2 DLLs come from 3 different builds
   (2019-2020) and are chained into ReShade 4.4. You can't pick a backend or resolution
   without hand-editing configs.
3. **Music is unreliable.** Miles 5.0e plays the `.imu` streams through DirectSound/waveOut,
   with a CD-audio (MCI) fallback. Old Miles builds are known to stutter or go silent on
   multi-core CPUs and modern audio stacks, which is why the bat file pins the game to one core.

## Architecture

```
FCLauncher.exe  (32-bit, sits next to the game or anywhere, reads fclauncher.ini)
  ├─ finds the game folder (its own dir, or the path in the ini)
  ├─ writes a fresh Focom.ini with correct absolute paths at every launch
  ├─ copies in the chosen renderer DLL set (or none) from renderers/<name>/
  ├─ writes dgVoodoo.conf / ReShade.ini from the launcher options
  ├─ CreateProcess(focom.exe, SUSPENDED), sets CPU affinity, injects fcfix.dll
  └─ resumes the game

fcfix.dll  (injected hook DLL, uses MinHook)
  ├─ CD check: GetDriveTypeA / GetVolumeInformationA / GetLogicalDrives → fake a CD
  │   at the game folder, so no disc and no D:\ path are needed
  ├─ file redirect: CreateFileA / FindFirstFileA, maps leftover C:\GAMES\... and D:\... paths
  ├─ audio: timeBeginPeriod(1), AIL_set_preference tweaks (bigger buffers, force
  │   DirectSound or waveOut), optional per-thread affinity so only the audio and main
  │   threads are pinned instead of the whole process
  ├─ CD music: catch mciSendStringA("... cdaudio ...") and play tracks from files instead
  └─ window: borderless window, focus/Alt-Tab fixes, cursor clipping
```

## Rendering options (launcher setting `renderer=`)

| option       | what it is                                   | notes                                  |
|--------------|----------------------------------------------|----------------------------------------|
| `dgvoodoo`   | latest dgVoodoo2, D3D11 or D3D12 output      | default; resolution scale, MSAA, AF, vsync, borderless |
| `dgvoodoo+reshade` | the above with current ReShade         | keep the existing preset as an option  |
| `ddrawcompat`| DDrawCompat                                  | lighter, native-ish, good fallback     |
| `native`     | no wrapper                                   | for debugging only                     |

A **true widescreen** (more battlefield shown instead of a stretched 4:3 picture) needs the
game's projection and UI layout patched. That is a later reverse-engineering phase, after
the launcher and fixes work.

## Milestones

1. Launcher: portable paths, no-CD, affinity, renderer selection, ini file. **Done.**
   Still to add: a script to fetch the current dgVoodoo2 and ReShade into `renderers\`.
2. fcfix.dll: **loader, diagnostics, headless test mode, window management (borderless /
   windowed, Alt+Enter) and pause-in-background done.** Still to do: a free OS mouse cursor
   in windowed mode (the game captures the mouse through exclusive DirectInput).
3. Audio: the menu music repeats endlessly (user report). **Root cause found and fixed**:
   iMUSE streams into a 0.46 s looping DirectSound buffer whose feeder thread starved on
   the single core; fcfix raises it to high priority, pauses it with the game, and logs
   any remaining stalls. Needs confirming by ear.
4. Settings window. **Done** (renderer, dgVoodoo graphics, CPU core, CD check, game folder).
5. Widescreen. **Done (hor+, centred or stretched HUD).** Possible later: render the 3D
   world at the full wide resolution instead of stretching 640x480 (needs the game to
   accept a wider back buffer), and anchor HUD panels to the screen edges.

## Build

CMake + MSVC, x86 (Win32). MinHook vendored as a git submodule. Renderer DLLs are
downloaded by a script into `renderers/` and never committed.
