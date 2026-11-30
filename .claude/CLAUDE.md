# Force Commander wrapper

Goal: a portable launcher/wrapper for Star Wars: Force Commander (LucasArts, 2000, v1.1)
that runs from any folder, offers modern rendering options, and plays music reliably.

## Game install (reference only, never edit in place)

`E:\Games\ForceCommander` — the original install. The real game is `Resource\focom.exe`
(32-bit, MSVC6). `Force.exe` in the root is just an 8 KB stub launcher.

Facts found so far (2026-11-30):

- **Rendering**: DirectDraw / Direct3D immediate mode (DX6/7 era), `DirectDrawCreateEx`
  loaded dynamically. Already wrapped by **dgVoodoo2** (`DDraw.dll`, `D3DImm.dll`, `D3D8.dll`,
  `D3D9.dll`, with mismatched versions 2.62/2.71/2.8x, all from 2019-2020) plus
  **ReShade 4.4.2** as `dxgi.dll` on top of dgVoodoo's D3D11 output. Config: `dgVoodoo.conf`
  (2x res, 4x MSAA, `stretched_4_3`), `ReShade.ini`, preset `unrealfx.ini`.
- **Paths are hardcoded** in `Resource\Focom.ini` to `C:\GAMES\ForceCommander\...` and the CD
  check to `D:\` (`CheckCD`, `Movies D:\\Resource\Movies`). The install is on E:, so this is
  the main portability problem.
- **Data**: `Resource\forcecommand\*.rpk` archives, `forcecommand.gpl` workspace,
  saves in `GameFiles`, profiles in `Players`, options in `Options\FoCom.opt`.
- **Audio**: Miles Sound System 5.0e (`mss32.dll`, AIL_* sample API, DirectSound/waveOut).
  Music is `Resource\Music\*.imu` (LucasArts iMUSE streams) played as Miles samples; the exe
  also references `mciSendStringA` / `cdaudio` (CD audio path).
- `start-forcecommand.bat` runs with `start /affinity 1` (single core), a common fix for
  old-game timing/audio bugs.
- No registry keys for Force Commander exist on this machine.
- The game reads `Focom.ini` from its own folder. `Force.exe` just ShellExecutes
  `.\resource\focom.exe`. The installed `focom.exe` (dated 2020) runs fine with CheckCD
  pointing at a hard-drive folder, so the CD check is already lenient or patched.
- **Music bug reported by the user**: the menu-screen music repeats endlessly.

## Working copy

`game\` (git-ignored) is a full copy of the install used for testing. `build.bat install`
puts `FCLauncher.exe` there. Test with `game\FCLauncher.exe --no-launch`, then read
`game\fclauncher.log`. A real launch was verified on 2026-11-30: the game starts from D:,
pinned to core 0, and dgVoodoo plus ReShade come up on D3D11.

## Repo rules

- Never commit game files or third-party DLLs (see `.gitignore`). Users point the wrapper
  at their own install.
- Wrapper is 32-bit C/C++ (it must inject into a 32-bit process).
