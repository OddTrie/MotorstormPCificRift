# MotorStorm: PCific Rift

**Mud. Volcanoes. Native x64.**

<a href="https://recomplauncher.com/game/motorstormpcificrift"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

A static recompilation of *MotorStorm: Pacific Rift* (PS3, 2008) into a native Windows
executable. No emulator, no JIT: the game's PowerPC and SPU code is translated ahead of
time into C/C++, compiled with clang, and run on a D3D12 renderer that speaks RSX.

Built on [ps3recomp](https://github.com/sp00nznet/ps3recomp).

**[Download v0.1.18](https://github.com/OddTrie/MotorstormPCificRift/releases/tag/v0.1.18)**
for Windows and Linux / Steam Deck. You need your own copy of the game (see
[Install](#install)).

## Status

> **Beta.** The game is fully playable, but this is still a beta: expect bugs and rough
> edges. Please report what you find in [Issues](https://github.com/OddTrie/MotorstormPCificRift/issues).

It boots, it loads races, and you can drive a full race at a steady 30 fps.

![Race start on the beach, running natively on D3D12](docs/race-start.webp)

- ✅ PPU code recompiled (11,722 functions)
- ✅ SPU jobs and SPURS workloads lifted
- ✅ Boots to the front-end menus on D3D12
- ✅ Races load (~10 s) and are drivable with a pad or keyboard
- ✅ In-race rendering: sky, water, tyre tracks, shadows, decals, HUD and exposure fixed
- ✅ Performance: a steady 30 fps (the game's native cap) on all 16 tracks, with
  only a brief dip in the first seconds of a race
- ✅ Mods and cheats, with an in-game menu
- ✅ Trophies, with progress
- 🚧 Optional 60+ fps mode with no frame limit (VSync keeps it to your screen's refresh rate, or a lower rate you pick):
  not steady yet. Held to 60, a race on Kanaloa Bay averages about 59 fps and holds 59-60 most of
  the time; other tracks may be lower. The start of a race is the weakest part, and the camera can
  stutter

Frame rates above were measured on a high-end PC: Intel Core i9-14900K, NVIDIA GeForce
RTX 4070, 64 GB DDR4-2133, Windows 11, at 1280x720. The recomp is mostly CPU-bound (PPU and SPU
code run on the host CPU), so slower CPUs will see lower numbers.

**Steam Deck:** about 26-27 fps on average in a race (lows around 20), at the default
settings, measured on a Steam Deck OLED on Kanaloa Bay. It's playable, but below the game's 30 fps target; the Deck's CPU is the limit.
Setting Shadows and Effects to Low (in the game's Options > Settings) makes races about a
quarter faster.

### System requirements

*These are for the current build. I'm still actively optimising, so they should come down
in future releases.*

- **Processor:** this is what matters most. You want a recent, fast desktop processor from
  Intel or AMD with a boost speed of around 5 GHz or more (the "max turbo" or "boost"
  figure on its spec sheet), and at least 6 cores, or 4 cores with hyper-threading. A fast
  processor with fewer cores beats a slow one with lots of cores. It must support AVX2 (most
  processors from 2015 or later do); without it the game can't be built, and Setup says so.
- **Memory (RAM):** 8 GB or more (the game itself uses about 2.5 GB). Slow memory is fine:
  it's developed on a PC whose RAM runs at only 2133 MHz.
- **Graphics card:** almost anything works, as long as it supports DirectX 12 (the game
  needs only its most basic level, feature level 11_0). A better graphics card won't make
  the game run faster at the default resolution. The oldest cards that can run it:
  - **NVIDIA:** GeForce GTX 600 series (for example a GTX 650) or newer.
  - **AMD:** Radeon HD 7000 series (for example an HD 7750) or newer.
  - **Linux / SteamOS:** Proton needs a newer card: GeForce GTX 900 series or Radeon RX 400
    series and newer. The Steam Deck works.

  Older cards (GeForce GTX 400/500, Radeon HD 6000 and earlier) aren't supported. The higher resolutions in the launcher (3x and 4x) do need a stronger card.
- **Older processors:** the race still runs fine, but the first few seconds can feel a
  little sluggish.
- **Too slow a processor:** the whole game plays in slow motion, because it was built to run
  at an exact speed and slows down with your frame rate instead of skipping frames.

### Screenshots

| | |
|---|---|
| ![Racing on the beach](docs/race-beach.webp) | ![Boosting through the jungle](docs/race-boost.webp) |
| ![Chasing the pack over rusty metal](docs/race-pack.webp) | ![The Festival main menu](docs/menu-festival.webp) |
| ![Garage menu](docs/menu-garage.webp) | ![Loading screen](docs/loading.webp) |

All shots are taken straight from the D3D12 backbuffer at 1280x720.

## What you need

Your own legally dumped copy of the game (BCES00129). This repo contains **no game
data, keys, firmware or recompiled game code**, and never will. Everything
title-specific is generated locally from your own dump.

## Install

Get the installer for your system from the
[latest release](https://github.com/OddTrie/MotorstormPCificRift/releases/latest):

- **Windows:** `MotorStormPR-0.1.18-windows-x64-setup.exe`. It needs the Visual Studio
  C++ build tools; the setup offers to add them (a download of about 4 GB).
- **Linux / Steam Deck:** `MotorStormPR-0.1.18-linux-x64.run`, started with
  `bash MotorStormPR-0.1.18-linux-x64.run`. No root needed: the build tools are downloaded,
  the game runs through Proton, and it can add itself to Steam.

Point the installer at your disc (the disc folder, `PS3_DISC.SFB` or a decrypted `.iso`).
It then builds the game on your PC: it decrypts the EBOOT with the official RPCS3, checks
that it is the tested version, recompiles the code and compiles it. This needs about
12 GB of free space, and the first build takes a while. The installers contain no game
files.

**With [RecompLauncher](https://recomplauncher.com/game/motorstormpcificrift):** install it
from the launcher's catalog and drop in your disc. The launcher uses the release's
`-windows-x64.zip` or `-linux-x64.tar.xz` (the same files, without the installer), builds the
game for you and shows its settings on the game's page. A disc folder is played from
where it is, so keep it; from an `.iso` the game data (12 GB) is copied into the game's
folder, and the image can then be deleted.

**Unpacked the zip yourself?** Start `MotorStormLauncher.exe` and press **Build game**: it asks for
your disc (the decrypted `.iso`, or `PS3_DISC.SFB` in the disc folder) and builds the game. On
Windows the build needs Microsoft's C++ tools: when they are missing, the launcher offers to
install them (free, about 4 GB).
**Game disc...** changes the disc later, for example after you moved its folder.

## Launcher

Start the game with `MotorStormLauncher.exe`. Its four tabs, **Game**, **Mods and cheats**,
**Saves** and **Trophies**, let you:

- turn mods on or off and choose which one wins when two change the same thing
- turn cheats on or off
- pick which screen to play on, 30 or 60+ fps, VSync, and the volume
- pick the game's language. Automatic follows the system language, which in Steam's Game
  Mode is English; any language on your disc can be picked instead (RecompLauncher has
  the same setting, or set `language=fr`, `de`, `es`... in `launcher.ini`)
- set the graphics (the **Graphics...** button): shadows, effects and detail distance
  (Low, Medium, High), and motion blur and debris (on or off). High is the game as it
  was made; Detail distance also has Ultra, which needs a fast CPU. Camera shake can be
  turned off there too, and camera zoom (the view swinging as you speed up or boost) set
  to hold the wide view.
- export your save to a .zip, import one (a save from RPCS3 works too; saves copied off
  a PS3 are encrypted and can't be used), delete it to start over, or go back to a backup.
  The launcher backs up your save before each Play when it has changed, and before every
  import, delete and restore, in the `save-backups` folder (the newest 10 of each).
- see your trophies and how far along you are, and import the ones you earned in RPCS3

It also tells you when a new version is out. Untick **Check for updates** to turn that off.

It remembers your choices for next time.

The same settings are in the game itself, under **Options > Settings** (also in the pause
menu's Options). Graphics changes apply the next time the game starts.

To change the controls, press **Controls...** in the launcher and pick **Keyboard keys** or
**Controller buttons**, or use **Keyboard controls** and **Controller buttons** on the in-game
settings page, where changes apply straight away. Each driving action can have two keys.
On a controller, picking a button that another action uses swaps the two. The game's button
prompts ("Press A to Skip", the pause menu's footer) show the key or button you set, with key
names as your keyboard layout shows them (Ø, Ä...). So do the controls pictures (before your
first race and in Options > Wireless Controller Configuration) and Photo Mode's controls list;
on a keyboard, the picture lights the keys you use.

**Vibration and motion steering:** controllers vibrate if the game's own setting is on (Options >
Wireless Controller Configuration). Besides Xbox-style controllers this works with DualSense, DualShock 4,
Switch Pro and, over USB, Stadia controllers. With DualSense, DualShock 4 and Switch Pro you can also steer
by tilting: pick the motion layout on the same page. Both are new, and only the Stadia controller's
vibration has been tried on a real one so far, so please report what doesn't work.

**Split screen (2 to 4 players):** after picking the number of players, each one presses a button
on their own controller to join. The keyboard can be one of the players. With more than one
monitor you can also give each player their own screen (experimental). If a controller drops out during a race,
the race waits until it is back and a button is pressed on it.

On Linux and the Steam Deck the launcher runs through Proton: open **MotorStorm PCific Rift
Launcher** from the app menu (or run `motorstorm-pr --launcher`). The plain MotorStorm PCific Rift
entry, and the one Setup adds to Steam, start the game straight away.

The launcher needs a small Linux helper for Build game, Play and mod builds, which those entries and `MotorStormPR.sh --launcher` start with it. Opened any other way (umu-run or Proton on `MotorStormLauncher.exe`, a Lutris or Heroic entry), it says so and shows the commands to use. To update an install by unpacking a newer `-linux-x64.tar.xz` over it, run `./MotorStormPR.sh --rebuild` in its folder (it needs the disc you set the game up with), or open the launcher with `./MotorStormPR.sh --launcher` and press **Build game**.

## Trophies

The game's own trophies work. A notice shows when you earn one, and the list is under
**Trophies** in the main menu and in the launcher. The names and icons come from your own
disc. Trophies aren't earned while mods are on.

## Mods

Mods live in the `mods` folder, one folder per mod. Your game files are never changed, so
turning a mod off puts everything back the way it was.

Press **F10** during the game (or hold **View / Select** and press **Start** on a controller) to turn mods and cheats on or off. Cheats and script-only mods work straight away;
mods that replace files, textures or shaders take effect the next time you start the game.
Online play is mod-free: turn every mod and cheat off to play online. You can also pick them in the
launcher before playing.

Some example mods to try (they start switched off):

- **Trainer**: infinite boost (F6) and super boost (F5), for you only
- **Evening race**: the first Kanaloa Bay race at sunset
- **Track remix**: that race moved to The Rift, bikes and ATVs only
- **Autumn jungle**: the palms and plants turn orange
- **Tall palms**: palm trees grow 2.5 times taller

---

*Not affiliated with Sony Interactive Entertainment or Evolution Studios.
MotorStorm is a trademark of Sony Interactive Entertainment.*
