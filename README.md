# Glidepath

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
Glidepath is a separate fork for Unreal Engine 5 games. It is not Ishimura Patch and
is not an official version of it. See [LICENSE](LICENSE) (Ishimura Patch's license,
included unchanged as it requires).

Glidepath reduces **traversal stutter** in Unreal Engine 5 games on DirectX 12: the
hitches when a game streams in a new area and creates hundreds of small GPU
resources in one frame.

## How it works

- **Suballocation** (from Ishimura Patch): the game's small GPU memory requests
  are carved out of a few large blocks made ahead of time, instead of each one
  being a slow round trip to Windows and the driver.
- **Engine settings**: Unreal reads console variables from the player's
  `Engine.ini`. Some games delete that file when they exit, so Glidepath writes
  its settings into it at **every launch, before the engine starts** - which
  also covers the very first boot. Only Glidepath's keys are changed.
- **NVIDIA Aftermath off**: many UE games ship with GPU crash dumps on, which
  slow every GPU memory request and change the driver's shader cache keys.
- Logs every hitch (`glidepath.log`), and saves a report if the GPU crashes.

Nothing in the game's files or code is modified. Glidepath loads as
`version.dll` (no ASI loader needed) and hooks only Direct3D 12.

## Install

1. Copy `version.dll` into the folder with the game's `*-Win64-Shipping.exe`
   (for example `Game\Binaries\Win64`).
2. Copy the game's profile from `profiles\` beside it, renamed to `glidepath.ini`.
   No profile yet? Launch once; `glidepath.ini` is created - set `[UE] ConfigFolder`
   to the game's folder under `%LOCALAPPDATA%` (the one with `Saved\Config\Windows`).
3. Launch the game. `glidepath.log` shows what was applied.

**Uninstall:** delete `version.dll` and `glidepath.ini`.

Don't use it in games with anti-cheat (Easy Anti-Cheat, BattlEye) or in online
competitive modes.

## Building

`build.bat` (Visual Studio or Build Tools 2022, "Desktop development with C++").
Output: `dist\version.dll`.

## Changes from Ishimura Patch

Marked `GLIDEPATH` in the source.

- Loads as `version.dll` (`proxy.cpp`, `version.def`) and passes all of Windows'
  `version.dll` functions through.
- `ue5.cpp`: writes the game's `Engine.ini` at launch from `[UE.SystemSettings]`.
- Dead Space / Frostbite-only parts left out: engine settings in memory
  (`frostbite.h`), the texture pool cap, the data read throttle, the
  development probe. Reflex is left to the game by default.
- New default `glidepath.ini` (`glidepath.default.ini`) for UE5.

## Credits

- Ishimura Patch by lukeman3000 - the D3D12 suballocation, logging and crash
  report this is built on: https://github.com/lukeman3000/ishimura-patch
- MinHook by Tsuda Kageyu (`third_party/minhook`, its own license).
- Engine settings informed by community UE5 stutter research, including the
  Silent Hill 2 Stuttering Fix by xNestya (behaviour observed from its logs only;
  no code used).
