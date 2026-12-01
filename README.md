# Cronos: The New Dawn - Traversal & Shader Stutter Fix

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
This is a separate fork (its engine is called Glidepath), not Ishimura Patch and not an
official version of it. See [LICENSE](LICENSE) - Ishimura Patch's license, included
unchanged as it requires.

Unofficial fan-made fix. Not affiliated with or endorsed by Bloober Team or Epic Games.

Reduces the stutter in Cronos: The New Dawn (PC, DirectX 12, Unreal Engine 5): shader
compiles mid-play, and part of the hitching when the game creates GPU resources. DLSS and
frame generation keep working - the game stays on DirectX 12, Glidepath only hooks it.

## Results (RTX 4090, Ryzen 9 9950X3D)

- **Shaders:** every shader the game needed mid-play was either preloaded or got a
  stand-in that compiled in the background (2,023 in one session, all ready within
  0.1 s, one draw skipped) - no shader hitches while playing.
- **After an area has loaded:** 1.5 minutes of play with no frame over 36 ms
  (17-19 ms worst in most 30-second stretches, against a ~14 ms average at 4K).
- **What is left:** the first time you enter a new area, a few 250-450 ms hitches as
  the game sets the area up - it makes ~40 GPU memory heaps in one frame and does its
  own setup work on its main thread. Going back and forth through the same place is
  smooth. Glidepath can't safely take that part over (an experiment that made the heaps
  ahead of time froze the game; it lives on the `experimental-heapcache` branch).

Tested on one PC so far. Reports from other hardware are welcome - attach `glidepath.log`.

## Install

1. Download the latest release.
2. Copy `winmm.dll` and `glidepath.ini` into
   `Cronos. The New Dawn\Cronos\Binaries\Win64\`
   (the folder with `Cronos-Win64-Shipping.exe`).
3. Play. `glidepath.log` in the same folder shows what was applied.

**Uninstall:** delete `winmm.dll`, `glidepath.ini` and `glidepath_pipelines.bin` from that
folder.

Remove other stutter tools that hook Direct3D 12 pipelines first (SCSKiller's
`d3d12.dll`, for example) - two tools doing that at once isn't tested.

## Two options

The download has two settings files:

- **`glidepath.ini` - Option B (the default): stand-in pipelines.** When the game needs a
  graphics pipeline that hasn't been built on your PC yet, it gets a stand-in at once and
  the real one compiles in the background; what it draws appears a few frames late the
  first time, instead of the frame stalling. This is the option tested above.
- **`Option A\glidepath.ini` - Option A: no stand-ins.** If you see anything wrong on
  screen (objects missing for more than a moment, flicker), use this one instead: copy it
  over the other `glidepath.ini`. Shaders are then recorded in the first session and
  preloaded from the second, with no pop-in.

Both options record every pipeline the game builds (`glidepath_pipelines.bin`, beside the
DLL; it holds the game's own compiled shaders, so it is made on your PC and never
shared) and build them all in the background at the next launch.

## How it works

- **GPU memory suballocation** (from Ishimura Patch): the game's small GPU memory
  requests are carved out of a few large blocks made ahead of time, instead of each one
  being a slow round trip to Windows and the driver. The blocks may take up to 40% of
  the graphics memory Windows gives the game, and none is added once the card is at 90%
  of its budget.
- **Shader recording and preloading**: every pipeline is recorded and, at the next
  launch, built on background threads; when the game asks for one that exists it gets
  it back at once.
- **Stand-in pipelines** (Option B): described above. Compute pipelines are never stood
  in for - skipping compute work can break effects that last.
- **The right GPU:** Unreal Engine makes a test device on every graphics adapter at
  startup; Glidepath binds to the game's own device on the primary GPU (some PCs list
  the same GPU several times, or have an integrated GPU first).
- The game's copy queue runs at high priority, so new areas' uploads finish sooner.
- Logs every hitch to `glidepath.log` with what caused it (**F8** marks a stutter),
  saves a report if the GPU crashes, and keeps the previous launch's log as
  `glidepath.last-launch.log`.

Engine settings are **not** written for this game (`[UE] Enabled = 0`): Cronos never reads
`Saved\Config\Windows\Engine.ini` (it deletes it). Nothing in the game's files or code is
modified. The fix hooks only Direct3D 12.

## Settings

Everything is in `glidepath.ini`. **F9** switches the memory fix on and off while
playing (rising chime = on). `[Shaders] Async = 0` turns the stand-ins off,
`Preload = 0` the preloading.

## Building

`build.bat` (Visual Studio or Build Tools 2022, "Desktop development with C++").
Output: `dist\winmm.dll` (and the same file as `dist\version.dll`).

## Changes from Ishimura Patch

Marked `GLIDEPATH` in the source.

- Loads as `winmm.dll` or `version.dll` (`proxy.cpp`; export list generated by
  `tools/gen_proxy.py` from Windows' own DLLs) and passes their functions through.
- `pso.cpp`: records the game's pipelines, preloads and holds them, and the stand-in
  pipelines (`[Shaders] Async`).
- Extra memory pools for upload, readback and zero-filled requests; an automatic pool cap.
- Frame timing that falls back to the kernel's present calls when something else in a
  game takes over DXGI's Present.
- `ue5.cpp` (Engine.ini settings), `sampler.cpp` (hitch recorder), `uecon.cpp` (console
  variables after startup), `display.cpp` (display mode cache), `input.cpp` (controller
  recorder for automated test runs): off in this profile.
- Dead Space / Frostbite-only parts left out: engine settings in memory
  (`frostbite.h`), the texture pool cap, the data read throttle, the development probe.
  Reflex is left to the game.
- This game's profiles: `profiles/Cronos-OptionB.ini` (shipped as `glidepath.ini`) and
  `profiles/Cronos.ini` (Option A).

## Credits

- Ishimura Patch by lukeman3000 - the D3D12 suballocation, logging and crash report this
  is built on: https://github.com/lukeman3000/ishimura-patch
- MinHook by Tsuda Kageyu (`third_party/minhook`, its own license).
