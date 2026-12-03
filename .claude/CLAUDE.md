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
- Mouse object (2026-12-01): thiscall update `0x67a170` (prologue 83 EC 34 53 55 56 8B F1),
  the only GetDeviceState caller; Ghidra doesn't list it as a function. Cursor at +0x38/+0x3c,
  range [+0x28,+0x30] x [+0x2c,+0x34] = 0..800 x 0..600; +0x40/+0x44 = push past the edges;
  +0x48/+0x4c = movement since last read (menus/HUD only re-read the cursor when non-zero);
  +0x6c set and +0x24 clear = it SetCursorPos'es the Windows cursor to the game cursor.
  Edge-scroll zone: x=638/640 scrolls, 630/640 doesn't. fcfix FreeCursor syncs the game
  cursor to the Windows one (non-exclusive DirectInput); headless test with
  `FCFIX_FREE_CURSOR=1` and input `cursor=x/y` (640x480 coords, -1/-1 = outside).
- dgVoodoo (windowed) re-sizes the game window to its resolution (1280x960 client) about every
  2 s via SetWindowPos with SWP_NOSENDCHANGING (bypasses WM_WINDOWPOSCHANGING): that was the
  "full screen drops to quarter screen" report. fcfix swaps user32's `jmp [slot]` stub target
  for SetWindowPos and drops moves/resizes of the game window it didn't make (log: "blocked
  SetWindowPos ... from DDRAW.DLL"). Headless repro actions: `altenter`, `wmclick=x/y`
  (real Windows click messages), `pshot` (saves dgVoodoo's presented frame + client size).
- Compact HUD (2026-12-01): mission frame = sky (far, widened "world camera" stage), far
  world 0.51-0.98, near world 0.04-0.51 (troopers, terrain; NOT widened: `IsHudStage` calls
  any slice below 0.1 HUD), thin HUD slices 0.03/0.01, 2D 0.055/0.036/0.000. HUD band =
  game rows 312-480 (tabs and tooltips 294-312); its panel art is ONE mesh in an optimized
  (unreadable) VB with texture hash 0x8a5e25cd709d3119 Imperial / 0xe27364efb598b728 Rebel
  (also the mission-layout signal).
  fcfix draws every 2D/HUD draw once per "pass" (viewport = new place, projection
  post-transform), so meshes needn't be read. The engine draws, clips, culls and picks the
  world only above row 312; fcfix stretches rows 0-312 to the full height and scales the
  world stages' vertical (`_22` per draw, camera `+0xf8` for culling/picking).
- Unit hover/picking uses D3D clip-status extents: each unit part is drawn VISIBLY between
  SetClipStatus (0x752C9E) and GetClipStatus (0x752ACE). fcfix draws those once invisibly
  (blend zero/one) in the game's space for the measurement, then visibly, and restores the
  extents. Never lock game vertex buffers with DDLOCK_WAIT (hung the game; use DONOTWAIT).
- Mouse vtable (0x7d2850): +0x28 update, +0x38 getter (pos<<2), poll 0x67a530 returns pos,
  pushes and moves to the consumers.
- Test switches: `FCFIX_HUD=compact|center`, `FCFIX_HUD_SCALE`,
  `FCFIX_WORLD_STRETCH=0`, `FCFIX_TEST_PASSES=0|1`; input `drawlog` (logs one frame's draws:
  layer, slice, box, texture hash, "-measure"); fcfix logs `EXCEPTION` and `HANG` (main
  thread stack when no frame for 4 s).
- Test scripts pass paths to .NET: give `-Out` as an absolute path, or .NET resolves it
  against a stale working folder after a `Set-Location`.
- Find FOV readers/writers with `FCFIX_WATCH_FOV=1` (hardware watchpoint, logs code addresses);
  `FCFIX_WATCH_NEAR=<ofs>` watches a field of the near world stage camera. The logged address
  is the instruction AFTER the access.
- Culling (FUN_00743220) rewrites the stage camera's +0xf0..+0xf8 every frame (+0xf8, the
  vertical factor, back to 1.0 at 0x74333b) and reads +0xf8 at 0x7433b5 before the stage
  setup runs, so scaling +0xf8 in the stage hook never reached culling. fcfix patches that
  read (stub applies k*e far / e near). Without it the compact HUD's taller view showed blue
  holes at the far edge of the terrain (reported in a skirmish).
- Near world stage (2026-12-02): now widened too (troopers/terrain were drawn 4:3, ~33% too
  wide). HUD 3D panels (pause frame, slide-in panels) are drawn in that same stage with an
  identity VIEW matrix (contains -0.0: compare values, not bytes); DrawHudPasses un-widens
  those per draw so parked panels stay off screen. `FCFIX_WIDEN_NEAR=0` = old behaviour.
- Drag-select rectangle = four 2D line draws (zero width or height): BoxOf pads boxes by
  2 px or the pass clipping drops them. Input actions `down` / `up` for drags.
- Hang watchdog must never Log while the main thread is suspended (it may hold the log
  lock: deadlocked the whole game). Crashes go to `fcfix_crash.log` via lock-free WriteFile.
- Camera smoothness (2026-12-02): the game advances its camera only when GetTickCount
  changes (~15.6 ms, so 64 steps/s at any frame rate). fcfix's GetTickCount hook returns a
  ms-accurate count from QPC (`FineTickCount`, same rate and start; `FCFIX_FINE_TICKS=0` =
  off): camera now moves every frame, same speed (measured: 0.7 s hold of W moved 133.9 vs
  134.2, Q turned 72.4 deg both). Logic timer: timeSetEvent 20 ms periodic (0x6B543B).
  The camera is NOT in the D3D view matrix (constant); master camera struct (copied 0x9c
  bytes into stage cameras): +0x04..+0x24 3x3 rotation, +0x28/+0x2c/+0x30 position
  (x, height, z). `FCFIX_DUMP_CAMERA=1` logs its changed fields with timestamps.
  `tools\skirmish-test.ps1` = skirmish route with retries.
- Camera feel (measured 2026-12-02, `tools\camera-response.py` on a run with
  `FCFIX_DUMP_CAMERA=1` and `hold=` steps; fcfix logs `keydown/keyup` times): W starts
  moving 0.1-0.2 s after key-down, reaches full speed (~305 units/s) after ~0.7 s, glides
  ~0.4 s after release; Q similar. That ramp/glide is the game's own camera dynamics, not
  rendering. Search for the controller so far: stage setup 0x742295 builds each stage's
  camera from a per-stage object (stride 0x1E0, pose at +0x04..+0x30, arg [esp+0x484]);
  that object's position is written only at 0x66bb0b, which is itself a copy (rep movsd)
  from another entry of the same array (+0x10 per 0xF0 entry, function 0x66b6d0). The code
  that integrates the speed is further up. Tools: `FCFIX_DUMP_VIEWOBJ=1`,
  `FCFIX_WATCH_MASTER=<ofs>` plus input `watcharm` (write watchpoint on ALL threads).
- Camera controller FOUND (2026-12-02): it is game SCRIPT code (Ronin VM, scripts in
  forcecommand.rpk, natives looked up as library/function ids, e.g. vector add = lib 385 fn
  51 at 0x6041a0). The script runs in the ~8 Hz sim tick (target changes every ~125 ms) and
  hands its pose to the view's SetPose 0x66a4f0 (thiscall (viewId, pose*), prologue
  53 8B D9 8B 4C 24 08 56); the per-frame copy 0x66b780 copies view slots (0xF0 each) into
  child slots. Script vars relative to the drawn position P (floats): P+0 drawn pos, P+3
  drawn look-at, P+15 pose (rows right/up/fwd, P+24 pos), P-27 newest target, P+27 previous,
  P+33 older; look-at points P-12 / P+69 / P+75. Drawn = lerp(older, previous) over the tick
  (2 ticks lag); the newest target = drawn pos + velocity*lookahead, so on release it snaps
  back to where the camera was drawn (the ~14-unit bounce). fcfix ResponsiveCamera hands
  SetPose lerp(previous, newest) + rebuilt look-at (script state untouched; skips poses that
  don't fit the layout). `FCFIX_WATCH_CHASE=1` (with FCFIX_DUMP_VIEWOBJ + `watcharm`) climbs
  the copy chain with watchpoints and dumps the script vars ("scriptvars").
- Mission overlays (2026-12-03): objectives/pause/slide-in panels = identity-VIEW draws in a
  world-projection stage whose slice starts < 0.5 (objectives: 0.038); the sky is ALSO
  identity-ish but in a THIN far slice (~0.99), so it counts as "2D" in DrawHudPasses: keep
  slices >= 0.5 out of overlay routing. While an overlay is up, its panel and the 2D above
  the HUD band go to a centred 4:3 pass (as menus) and HudMapCursor maps like menus.
  `FCFIX_OVERLAY=0|2` test switch (off / panel only). drawlog tags `-overlay` / `-idview`.
- Menu speed (2026-12-03): menu animations follow the game clocks plus the 20 ms timer
  (started in the menus). fcfix warps timeGetTime/GetTickCount/QPC for the main and timer
  threads only and fires the periodic timer extra times while !g_missionMode
  (`[Display] MenuSpeed`, `FCFIX_MENU_SPEED`; headless defaults to 1 because the nav
  scripts click at fixed times). Music feeder keeps real time (verified with
  FCFIX_AUDIO_LOG). Second test copy: `game2\` (hard links for big files) lets headless
  tests run while the user plays from `game\` (`headless-test.ps1 -Game ...\game2`).
- Unexplored terrain (2026-12-03): near chunks are drawn with FVF 0x112 (no colours) and an
  all-black material; vertex-coloured terrain (0x152, optimized VBs, diffuse+ambient source
  COLOR1) has black colours there. fcfix `RevealTerrainScope` gives both ambient from the
  material (x 2*RevealTerrain). Far unexplored chunks (Dune Sea) are 0x112 with TSS0
  COLOROP DISABLE: fcfix turns on MODULATE with the "ground texture" = the texture with the
  most vertices among this frame's seen (0x152) terrain draws, else the last frame's winner
  (the still-bound texture was often a unit/track texture when the view was mostly unexplored). drawlog now logs lighting/material/TSS state for 3D draws.
  Scene fog is enabled with colour 0x55aaff (blue haze), ambient 0x7c7c5a.
- Single Player also has a Skirmish entry (no DirectPlay); the nav file uses Multiplayer.
- Skirmish route: `tools\nav-skirmish.txt` (free-cursor clicks: Multiplayer, name, TCP/IP,
  Host, session name, slot 2 = computer, start) -> Rebel side on The Dune Sea at ~60 s.
  Input `hold=<vk>/<ms>` holds a key (Z = raise camera). Hosting may trip a firewall prompt.
- Windows Defender flags the launcher as `Behavior:Win32/DefenseEvasion.A!ml` (injection
  plus debug tricks); the user allowed it on 2026-12-01. Keep debug-register and thread-
  suspension tricks behind test switches.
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
