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
- **Music bug reported by the user**: the menu-screen music repeats endlessly. Root cause
  found 2026-12-01: the game's Digital iMUSE engine creates its OWN DirectSound object
  (CoCreateInstance CLSID_DirectSound, not via Miles) and streams music into a looping
  buffer of only 40960 bytes = 0.46 s (22 kHz stereo). Its feeder thread runs at normal
  priority on the single pinned core; when the main thread hogs the core (e.g. the
  lost-mode spin) the feed stalls and DirectSound loops stale audio. Reproduced headless:
  2.6 s stall without fix, none with fcfix raising the feeder to THREAD_PRIORITY_HIGHEST.
  fcfix logs any "Music: feed stalled" in fcfix.log. Music files are MCMP-compressed iMUSE
  (.IMU, opened with fopen); Miles only plays sound effects.

## Engine facts (from fcfix.dll logs and Ghidra, 2026-12-01)

- Renders everything through D3D7 `DrawIndexedPrimitiveVB` with untransformed XYZ vertices;
  3D uses perspective projections, HUD/menus use orthographic ones (both via
  `SetTransform`). Menus always run at 640x480.
- Game settings live in the registry VirtualStore:
  `HKCU\Software\Classes\VirtualStore\MACHINE\SOFTWARE\WOW6432Node\LucasArts Entertainment Company LLC\Force Commander\v1.0\Settings\Screen`.
  `Size` is the resolution choice (engine setting 110 = Size*2 + Allow32bpp); it is only
  used once a mission starts, via the game scripts.
- Projection builder `FUN_007714d0`, called from the stage-camera virtual method
  `FUN_0074eb80` (vtable slots 0x7d8cd0, 0x7db4c8). Camera struct: +0x54 perspective,
  +0x57 FOV is horizontal, +0x58 tan(FOV/2) (0.2 in missions). fcfix widens +0x58 for hor+.
- The game only renders while `IDirectDraw7::TestCooperativeLevel` succeeds; dgVoodoo
  fails it (DDERR_NOEXCLUSIVEMODE) when its window isn't in front. fcfix fakes success in
  headless mode.
- Input: DirectInput 5 mouse via `GetDeviceState` (exclusive, foreground); keyboard via
  window messages.
- When exclusive mode is "lost" the game spins on TestCooperativeLevel (~65k calls/s) on its
  single pinned core: that was the "laggy PC, unresponsive window" report (2026-12-01).
  Fix: dgVoodoo always windowed, fcfix owns the window and reports "not lost".
- Camera copy operator `FUN_006757d0` (thiscall, copies 0x9c bytes incl. FOV): the game
  copies its master camera into the stage cameras when the view changes. Culling setup
  `FUN_00743220` reads the FOV right after (tanX = fov, tanY = fov * stage[+0xf8] * H/W) and
  builds frustums via 0x784610 / 0x7826a0, before stage setup runs. fcfix inline-hooks the
  copy (prologue 53 55 8B 6C 24 0C 8B D9) and scales stage +0xf8 by k for the vertical.
- The game has ONE cursor position (640-wide coords) for HUD and 3D picking. With the HUD
  squeezed (Hud=center) world clicks drift at the sides; Hud=stretch is consistent (verified
  by hover tests on off-centre units). Hover boxes stay on the last hovered unit, so only the
  first hover in a test is meaningful.
- Find FOV readers/writers with `FCFIX_WATCH_FOV=1` (hardware watchpoint, logs code addresses).
- Performance (2026-12-01, headless uncapped): raw rendering is not the limit (300-600 fps
  in a mission); play is vsync-capped at 60 Hz. dgVoodoo's DDraw.dll is packed: don't walk
  its import table; fcfix hotpatches d3d11.dll/dxgi.dll exports (mov edi,edi prologue)
  instead. dgVoodoo makes a 1x1 and a 1280x960 swap chain (R8G8B8A8, blt model) and gets
  its factory from the device. Flip model + vsync stalls on the hidden desktop, so headless
  forces vsync off. Thread split = best throughput; low latency costs uncapped fps (by
  design). The 70-130 ms hitches in missions happen in every configuration (game-side).
  Benchmark: `tools\bench.ps1 -Label x -Env @{FCFIX_LOW_LATENCY='0'; FCTEST_SPLIT_THREADS='0'}`.
- Missions (forcecommand.rpk strings): campaign miss01..miss24 titled Desert Training x3,
  Assault on Ruul x2, Crisis on Sarapin x2, The Trap at Yavin IV, The Battle of Hoth,
  Surprise at Endor, The Massacre on Abridon x3, Escape From Kalaan, Return to Ruul x2,
  The Walker Gambit x2, Redemption at Abridon x2, The Alliance Strikes Back, The Siege of
  Coruscant x3. A level-select screen exists ("IMPERIAL MISSIONS / REBEL MISSIONS").
- Profile Players\FoCom000.sfe (1920 bytes): len-prefixed name at 0x0, int at 0x14 =
  campaign progress (0 = Desert Training; non-zero -> Campaign loads the "Imperial Briefing
  Room" hub), second len-prefixed string at 0x769. Cheat names: "TheWorldIsYours" (double-
  click a NEWLY created player = level select; could not trigger it with scripted input),
  "TheGalaxyIsYours" (in-mission: Ctrl+W wins, M = command points). Saves: GameFiles\*.sav.
- HUD 3D stages: mission frame has 8 stages; HUD 3D panels render in the depth slices from
  0.038 and 0.009 and must NOT be widened (else parked slide-in panels appear at the sides).
- Scripted mouse: moves are handed out 8 units per poll (no acceleration); 0.8 px per unit;
  the parked cursor sits at about (6,3). Input actions: key=, click, dclick, move=, type=,
  wmdbl=x/y, altf4, blur=ms.
- Other test switches: `FCFIX_AUDIO_LOG=1` (Miles calls, file opens, DirectSound streaming
  every 3 s), `FCFIX_TEST_NO_FAKE=1` (reproduce the lost-mode spin),
  `FCFIX_NO_MUSIC_PRIORITY=1` (no feeder boost). Launcher `--affinity=<mask>` per run.
- The game's clocks are timeGetTime, GetTickCount, QueryPerformanceCounter plus
  timeSetEvent timers; fcfix holds all of them while paused in the background.
- Textures (2026-12-01): the game fills system-memory textures (caps 0x00401808, mostly
  A8R8G8B8, some 1555; no colour keys) and copies them with `IDirect3DDevice7::Load` (vtable 43)
  into ALLOCONLOAD card textures; it keeps Loading ~8/s in missions (texture cache). fcfix
  hashes the Load source, dumps to `textures\dump\`, and swaps replacements in `SetTexture`
  (vtable 35). Menus + Desert Training = 266 textures (156 are 64x64); 4x upscale = 100 MB
  of PNGs, mission still 550-690 fps headless. Magenta texels in dumps are alpha 0.
- With the managed (bigger) window the main menu appears ~2 s later; the nav script in
  tools/ was shifted by 3 s for that.

## Testing

Always test headless (`tools\headless-test.ps1`): hidden desktop, muted, closes itself.
Never start the game visibly on the user's screen unless they ask.

## Working copy

`game\` (git-ignored) is a full copy of the install used for testing. `build.bat install`
puts `FCLauncher.exe` there. Test with `game\FCLauncher.exe --no-launch`, then read
`game\fclauncher.log`. A real launch was verified on 2026-11-30: the game starts from D:,
pinned to core 0, and dgVoodoo plus ReShade come up on D3D11.

## Repo rules

- Never commit game files or third-party DLLs (see `.gitignore`). Users point the wrapper
  at their own install.
- Wrapper is 32-bit C/C++ (it must inject into a 32-bit process).
