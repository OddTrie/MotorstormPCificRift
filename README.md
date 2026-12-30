# MotorStorm: PCific Rift

**Mud. Volcanoes. Native x64.**

<a href="https://recomplauncher.com/game/motorstormpcificrift"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

*MotorStorm: Pacific Rift* (PS3, 2008) as a native PC game. It is a static recompilation, not an
emulator: the game's PowerPC and SPU code is translated to C/C++ ahead of time, compiled with clang,
and drawn with Direct3D 12. Built on [ps3recomp](https://github.com/sp00nznet/ps3recomp).

**[Download the latest version](https://github.com/OddTrie/MotorstormPCificRift/releases/latest)**
for Windows and Linux / Steam Deck. You need your own copy of the game: see [Install](#install).

**On this page:**
[Features](#features) ·
[Screenshots](#screenshots) ·
[Install](#install) ·
[System requirements](#system-requirements) ·
[The launcher](#the-launcher) ·
[Controls](#controls) ·
[Split screen](#split-screen) ·
[Trophies](#trophies) ·
[Mods](#mods)

![A buggy splashing through the river at Cascade Falls](docs/cascade-falls.webp)

> **Beta.** The game is fully playable, but expect bugs and rough edges. Please report what you find
> in [Issues](https://github.com/OddTrie/MotorstormPCificRift/issues).

## Features

- All 16 tracks at a steady 30 fps, the game's original speed
- 60+ fps (experimental), with VSync and a choice of refresh rates
- Split screen for 2 to 4 players, with a screen per player if you have the monitors (experimental)
- Resolutions up to 5K, ultrawide screens, and graphics settings
- Controllers with vibration and motion steering, keyboard, and steering wheels (experimental)
- Trophies, mods and cheats
- Save import and export, including saves from RPCS3

## Screenshots

| | |
|---|---|
| ![A burning rally car next to the lava on Scorched](docs/scorched.webp) | ![A big rig and its tyre tracks on Mudslide](docs/mudslide.webp) |
| ![A monster truck heading for a ramp on The Edge](docs/the-edge.webp) | ![Two big rivals side by side on Caldera Ridge](docs/caldera-ridge.webp) |
| ![A burning buggy at sunset on Wildfire](docs/wildfire.webp) | ![Split screen with four players at Cascade Falls](docs/split-screen.webp) |

All taken straight from the game: drawn at 4K, shown at 1920x1080, with Shadows on Ultra and motion blur off.

## Install

### What you need

- **Your own legally dumped copy of the European version (BCES00129)**, decrypted: the disc folder or
  an `.iso`. Other regions have different code and don't work.
- About 12 GB of free space, and some patience: the game is built on your PC, and the first build
  takes a while.

This repo and the installers contain **no game data, keys, firmware or recompiled game code**, and
never will. Everything is made on your PC from your own dump.

### Windows

Download the `-windows-x64-setup.exe` from the
[latest release](https://github.com/OddTrie/MotorstormPCificRift/releases/latest), run it and point it
at your disc. The build needs Microsoft's C++ tools; Setup offers to install them (a download of about
4 GB).

### Linux / Steam Deck

Download the `-linux-x64.run` and start it with `bash`, followed by the file's name. Don't use root or
sudo: the build tools are downloaded for you, the game runs through Proton, and Setup can add it to
Steam.

### RecompLauncher

Install it from [RecompLauncher's catalog](https://recomplauncher.com/game/motorstormpcificrift) and
drop in your disc. It builds the game for you and shows the settings on the game's page.

### Without an installer

Unpack the `-windows-x64.zip`, start `MotorStormLauncher.exe` and press **Build game**. It asks for your
disc and offers to install the C++ tools if they are missing. On Linux, unpack the `-linux-x64.tar.xz`
and run `./MotorStormPR.sh --launcher` instead.

### Good to know

- **Keep your disc folder** if you use one: the game plays from it. From an `.iso` the data is copied,
  so you can delete the `.iso` afterwards.
- **Moved the disc folder?** Press **Game disc...** in the launcher.
- **Updating:** run the new Setup and pick the same folder. Your game files, saves and settings stay.
  If you unpack the `.tar.xz` over an older version, run `./MotorStormPR.sh --rebuild` after it.

## System requirements

*These are for the current version. I'm actively working on more optimisations, so they should come down over
time.*

- **Processor:** this matters most.
  - **For a steady 30 fps:** about an Intel Core i5-6500 (4 cores, 2015) or an AMD Ryzen 5 1600
    (6 cores, 2017), or anything faster. This is an estimate: on a newer PC slowed down to about those
    speeds, three of the heaviest tracks held 30 fps. At about Ryzen 3 1200 speed they dropped frames.
  - **For 60+ fps:** a recent desktop processor with a boost speed around 5 GHz and at least 6 cores.
  - It must support AVX2. Most processors from 2015 or later do, but some Pentium and Celeron models don't.
- **Memory:** 8 GB or more. Slow memory is fine.
- **Graphics card:** any card with DirectX 12 support is enough at the default resolution. A better one
  only helps at 3x and 4x resolution, or with a screen per player.
  - **Windows:** GeForce GTX 600 series, Radeon HD 7000 series, or newer
  - **Linux / SteamOS:** GeForce GTX 900 series, Radeon RX 400 series, or newer (needed by Proton)

If the processor is too slow, the game plays in slow motion instead of skipping frames. Setting Shadows,
Effects and Detail distance to Low helps.

### How fast it runs

- **Fast PC** (Core i9-14900K, GeForce RTX 4070, 1280x720): a steady 30 fps on all 16 tracks. Held to 60,
  a race on Kanaloa Bay averages about 59 fps; other tracks may be lower, and the camera can stutter.
- **Steam Deck OLED:** about 30 fps on The Rift, with dips to 28-29. The other tracks haven't been measured
  with this version and may be slower. If so, set Shadows and Effects to Low.

## The launcher

`MotorStormLauncher.exe` starts the game and has its settings, and remembers them:

- **Game:** screen, frame rate, VSync, resolution, volume and language. **Graphics...** has shadows,
  effects, detail distance, motion blur, debris, camera shake and camera zoom.
- **Mods and cheats:** turn them on or off, and choose which mod wins when two change the same thing.
- **Saves:** export, import, delete, or go back to a backup. Saves from RPCS3 work; saves copied off a PS3
  are encrypted and don't. Your save is backed up before you play and before anything replaces it.
- **Trophies:** your progress, and import of the trophies you earned in RPCS3.

It also tells you when a new version is out. Untick **Check for updates** to turn that off.

Most settings are in the game too, under **Options > Settings**. Graphics changes apply the next time the
game starts.

**On Linux and the Steam Deck**, open **MotorStorm PCific Rift Launcher** from the app menu or run
`motorstorm-pr --launcher`. The plain MotorStorm PCific Rift entry, and the one in Steam, start the game
straight away. Don't open `MotorStormLauncher.exe` directly with Proton, Lutris or Heroic: Build game and
Play need a helper that only the entries above start.

## Playing

### Controls

Press **Controls...** in the launcher, or use the same options on the in-game settings page. You can change
the keyboard keys (two for each driving action) and the controller buttons, and the game's button prompts
follow your choice.

**Vibration** works with Xbox-style, DualSense, DualShock 4 and Switch Pro controllers, and with Stadia
controllers over USB. Turn it on under Options > Wireless Controller Configuration. On the same page you can
pick **motion steering** for DualSense, DualShock 4 and Switch Pro. Both are new, and only the Stadia
controller's vibration has been tried on a real one, so please report what doesn't work.

**Steering wheels** are experimental: see the [tester notes](docs/WHEEL_TESTING.md).

### Split screen

Pick the number of players, then each player presses a button on their own controller to join. The keyboard
can be one of the players. If a controller drops out during a race, the race waits until it is back and a
button is pressed on it.

With more than one monitor, each player can have their own screen. This is experimental and uses extra GPU
power.

### Trophies

The game's own trophies work, with a notice when you earn one and a list in the main menu. The names and icons
come from your own disc. You don't earn trophies while mods are on.

## Mods

Press **F10** in the game, or hold **View / Select** and press **Start** on a controller, to turn mods and
cheats on or off. Cheats and script mods work straight away; mods that replace files need a restart. Your game
files are never changed. Online play needs all mods and cheats off.

These examples are included, switched off:

- **Trainer:** infinite boost (F6) and super boost (F5), for you only
- **Evening race:** the first Kanaloa Bay race at sunset
- **Track remix:** that race moved to The Rift, bikes and ATVs only
- **Autumn jungle:** the palms and plants turn orange
- **Tall palms:** palm trees grow 2.5 times taller

Want to make your own? See the [modding guide](mods/README.md).

---

*Not affiliated with Sony Interactive Entertainment or Evolution Studios.
MotorStorm is a trademark of Sony Interactive Entertainment.*
