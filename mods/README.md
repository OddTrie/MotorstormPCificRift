# Mods

Each folder in `mods/` is one mod. Press **F10** in game (or hold **View / Select** and press **Start** on a controller) to open the mod menu and turn mods and cheats on or off. On a controller the d-pad moves, Cross / A toggles and Circle / B closes; the button hints at the bottom follow whichever device you used last. Outside the game, `MotorStormLauncher.exe` in the project root does the same, and also builds mods that ship a `build.py`.

Folders whose names start with `_` or `.` are not mods. `_sdk` holds the plugin header and examples, and `_cache` is the game's scratch space for modded archives.

## Quick start

```
python tools/new_mod.py my_mod --lua --patches
```

This creates `mods/my_mod/` containing `mod.toml`, an empty `files/`, a starter `main.lua` and a `patches.txt` template. New mods are switched on the next time the game starts, except those named `example_...`, which start off.

## Examples

These ship switched off. Turn them on with F10 or in `mods/mods.toml`. Each folder has its own README.

| Mod | Shows | To try it |
|---|---|---|
| `example_evening_race` | Replacing a game file: the Light Fantastic event ticket, changed to evening and 1 lap | Run `python mods/example_evening_race/build.py` first, then Festival → Kanaloa Bay → Light Fantastic |
| `example_track_remix` | A custom event: Light Fantastic moved to The Rift at evening, bikes and ATVs only (ticket fields, driver/class rules) | Run `python mods/example_track_remix/remix.py` first, then Festival → Kanaloa Bay → Light Fantastic. Don't combine with `example_evening_race` |
| `example_autumn_jungle` | Replacing textures in an `.rpk`: Kanaloa Bay's foliage turns orange | Run `python mods/example_autumn_jungle/build.py` first, then race at Kanaloa Bay |
| `example_tall_palms` | Editing meshes in an `.rpk`: Kanaloa Bay's palm trees 2.5× taller | Run `python mods/example_tall_palms/build.py` first, then race at Kanaloa Bay. Don't combine with `example_autumn_jungle` (same `.rpk`) |
| `example_stopwatch` | Lua: hotkeys, per-frame state, `require` | F7 starts and stops it, F8 logs a split; times appear in the game log |
| `example_collision_check` | Lua memory reads: proves in game that a geometry mod's collision was loaded (checks `example_tall_palms` by default) | Build `example_tall_palms`, run `python mods/example_collision_check/build.py`, enable both, race at Kanaloa Bay, look for `PASS` in the game log |
| `example_trainer` | Lua cheats: a `patches.txt` switch (shows in F10 and the launcher) driven by a script with a sanity check. Infinite boost, super boost and an on-screen speedometer (`ms.gauge`), for your vehicle only | Enable it, then in a race press F6 (infinite boost), F5 (super boost) or F4 (speedometer). F10 and the launcher list the same switches |
| `example_custom_track` | A new track with its own terrain: Kanaloa Bay copied to `track_custom01` with a 2.5 m bank across the first straight, a new Festival ticket that races on it, and a Lua check that the new collision is loaded and driven over. Mod `files/` can add new files to an archive, not only replace them | Run `python mods/example_custom_track/build.py` first (writes about 88 MB; `--flat` skips the bank), then Festival -> Earth Zone -> Custom Track 01, the first ticket, and look for `PASS` in the game log |

## Layout

```
mods/
  mods.toml                    which mods are on, and their load order (the game writes this)
  <name>/
    mod.toml                   optional: name, version, author, description
    files/...                  replacement or new game files, relative to PS3_GAME/USRDIR
    textures/*.rpl             texture replacements (same format as the top-level textures/)
    shaders/fp_ovr_XXXXXXXX.hlsl   fragment program replacements
    patches.txt                memory patches and cheats
    *.dll                      native plugins (see _sdk/msmod.h)
    main.lua                   Lua script (other .lua files in the folder can be require()d)
```

`mod.toml`:

```toml
name = "Bigger HUD"
version = "1.0"
author = "you"
description = "Scales up the race HUD."
```

## Replacing game files

Most game data sits inside `.psarc` archives. To get a file out to edit it:

```
python tools/psarc_extract.py <disc>/PS3_GAME/USRDIR/ms2.psarc --list gui/
python tools/psarc_extract.py <disc>/PS3_GAME/USRDIR/ms2.psarc --out mods/mymod/files gui/osd.gui
```

Edit the copy in `mods/mymod/files/` and leave it there. At boot the loader builds a virtual copy of the archive with your files in place. The original archive on disk is never changed. Files the game opens loose, outside any archive, are redirected to your copy.

When two mods replace the same file, the one lower in `[mods]` in `mods.toml` wins.

### Replacing textures inside an `.rpk`

Track, vehicle and environment textures live inside `.rpk` packs. To swap them:

```
python tools/psarc_extract.py <disc>/PS3_GAME/USRDIR/ms2.psarc --out work worlds/track_XBeach.rpk
python tools/rpk_inspect.py work/worlds/track_XBeach.rpk --dds tex sand      # name text or a 16-hex id
# edit tex/*.dds (DXT1/3/5 or 32-bit RGBA; keep the file names, any size)
python tools/rpk_pack.py work/worlds/track_XBeach.rpk mods/mymod/files/worlds/track_XBeach.rpk tex
```

Only the DDS files you pass are replaced. Everything else in the pack stays as it was. To find which track an event uses, look for the `track_*` name in `data/events/tickets/<event>.ticket` (Kanaloa Bay, for example, is `track_happy_jungle`). See `analysis/rpk/RPK_FORMAT.md` for the format.

### Editing meshes inside an `.rpk`

```
python tools/rpk_mesh.py work/worlds/track_happy_jungle.rpk --list palm          # name text or a 16-hex id
python tools/rpk_mesh.py work/worlds/track_happy_jungle.rpk --export obj palm
# edit obj/*.obj: move, reshape, add or delete; keep the drawN groups
python tools/rpk_mesh.py work/worlds/track_happy_jungle.rpk --import obj mods/mymod/files/worlds/track_happy_jungle.rpk
```

Each mesh becomes one OBJ (one group per draw call). You can move, scale and reshape vertices, and add or delete vertices and faces: keep the `drawN` groups (or their materials) so the importer knows which draw each face belongs to. New vertices copy their colour and other hidden attributes from the nearest old vertex. In Blender, import with "Keep Vert Order" and split by group off, and export with only "Apply Modifiers", "Include UVs" and "Write Normals" ticked. LODs often share a vertex buffer with the main mesh, so edits show up in those too.

The importer recomputes the mesh bounds so the game doesn't cull the new shape, and updates the object's collision to match: whatever move, scale, stretch or rotation takes the old vertices to the new ones is applied to the object's Havok shapes (it prints "fit exact" when the edit is exactly such a transform). A freely reshaped mesh keeps its old collision shape, moved along by the best fit. Terrain and water collision is not changed by `rpk_mesh` (see the next section), and objects you can drive through (bushes, small palms) have no collision to update; the importer lists those. `python tools/rpk_havok.py <pack.rpk> --list palm` shows the rigid bodies and their shapes. To edit textures and meshes in the same pack, run `rpk_mesh --import` on the output of `rpk_pack`.


### Editing terrain and water collision

```
python tools/rpk_terrain.py work/worlds/track_happy_jungle.rpk --list                     # terrain and water bodies
python tools/rpk_terrain.py work/worlds/track_happy_jungle.rpk --bump 280 -350 20 3 --out mods/mymod/files/worlds/track_happy_jungle.rpk
python tools/rpk_terrain.py work/worlds/track_happy_jungle.rpk --ridge 230 370 -350 12 2.5 --out ...
python tools/rpk_terrain.py work/worlds/track_happy_jungle.rpk --from-render edited.rpk --out ...
python tools/rpk_terrain.py <pack.rpk> --check --body all                                  # every triangle reachable?
```

The ground you drive on is one Havok triangle mesh (`GRAND_WORLD_MOPP` on Kanaloa Bay); each water area is another
(`water*`, pick it with `--body`). `--bump` raises or lowers a round patch (X Z RADIUS HEIGHT, negative HEIGHT
digs), `--ridge` a bank across the ground (X0 X1 Z HALF HEIGHT). Both move the matching ground render meshes too
(`--no-render` leaves them). `--from-render` goes the other way: reshape the terrain mesh with `rpk_mesh --import`,
then pass that pack and the collision vertices under moved render vertices follow it.

The hard part is the MOPP, Havok's compiled search tree over the triangles: a triangle moved outside the boxes the
tree holds for it is never found, so cars fall through it. `--mopp widen` stretches the existing tree's bounds (small
edits only), `--mopp rebuild` compiles a new tree for the whole body and writes it over the old code, and the
default `auto` widens when it can and rebuilds otherwise. The pack is only written if every triangle that was
reachable before still is. `example_custom_track` shows the whole thing on a new track slot, with an in-game check, and
its `--terrain-obj` option runs `--from-render` on terrain sculpted in Blender (passed in game). Untested so far:
edits to water collision in game.

File changes take effect on the next start. Each set of modded files gets its own game cache under `mods/_cache/`, because the game trusts its cache over the archive. You can delete that folder at any time.

## Memory patches and cheats (`patches.txt`)

```ini
# Lines before the first [section] are always on while the mod is enabled.
be32 0x00A1B2C0 0x00000001

[Infinite boost]
desc = Boost never runs out
mode = frame          # frame: write every frame. once (default): write when turned on,
                      # put the original bytes back when turned off
default = off
f32  0x00C0FFEE 1.0

[Some flag]
u8    0x00ABCDEF 1
be16  0x00ABCDF0 0x0102
bytes 0x00ABCE00 DE AD BE EF
```

The ops are `be32`/`u32`, `be16`/`u16`, `u8`/`byte`, `f32`/`float` and `bytes`. Addresses are guest (PS3) addresses, and values are written big-endian. Comments start with `#` or `;`, except in a `desc` line, which keeps all of its text. Cheats apply as soon as you toggle them in the menu, and their on/off state is saved in `mods.toml`.

The game is statically recompiled to x64, so patching PowerPC instructions does nothing. Patch data only: values, tables and flags. The addresses above are placeholders.

## Native plugins

Drop a DLL into a mod's folder. It exports `msmod_init` (required), and can also export `msmod_frame` and `msmod_shutdown`. These get an API for reading and writing guest memory, checking keys, and toggling the mod's cheats. See `_sdk/msmod.h` and `_sdk/example_plugin.c`. To build one with MSVC:

```
cl /LD /O2 /I mods\_sdk mods\_sdk\example_plugin.c /Fe:mods\mymod\example.dll
```

Plugin output goes to stderr (`analysis/boot/<run>.err.log` on test runs), prefixed with the mod name.

## Lua scripts

Put a `main.lua` in a mod's folder. It runs once at boot (Lua 5.4), in its own sandbox: no `io`, `os`, `debug`, `dofile` or `loadfile`, and `require` only finds `.lua` files in the mod's own folder. Everything goes through the global `ms` table:

| Call | Does |
|---|---|
| `ms.read8/read16/read32(addr)`, `ms.readf(addr)` | read big-endian guest memory (0 if the address is bad) |
| `ms.write8/write16/write32(addr, v)`, `ms.writef(addr, v)` | write; returns `true` on success |
| `ms.read_bytes(addr, n)` / `ms.write_bytes(addr, s)` | raw bytes as a Lua string |
| `ms.valid(addr, n)` | is the range mapped |
| `ms.frame()` | frames presented so far |
| `ms.key(k)` | is a key held, while the game window has focus. `k` is a VK code, a letter or digit (`"A"`), `"F1"`..`"F24"`, or `SPACE ENTER ESC TAB SHIFT CTRL ALT UP DOWN LEFT RIGHT ...` |
| `ms.cheat(name)` / `ms.set_cheat(name, on)` | read or flip one of this mod's `patches.txt` cheats (`nil` if there is no such cheat) |
| `ms.gauge(value [, max [, unit]])` | show a round dial in the top-left corner of the game (default max 240, unit `"km/h"`). Call it every frame while it should show; `ms.gauge(nil)`, or no call for 0.3 s, hides it. Only shown while driving. Drawn into the game's own frame, so it shows in fullscreen and in recordings |
| `ms.player_competitor()` | the local player's Competitor object (guest address), or `nil` before the first race. Its `+0x3D0` holds the vehicle position `x y z` and `1.0` (the velocity floats after it stay 0 in this copy). Works with the autopilot too |
| `ms.time()` | seconds from a high-resolution clock, for rates such as speed |
| `ms.alloc(size)` | zeroed guest memory for the mod's own data (up to 1 MB a call, 2 MB in all), or `nil` when it runs out. Never freed: allocate once and keep the address |
| `ms.log(...)`, `print(...)` | write to the log, prefixed with the mod name |
| `ms.mod_name`, `ms.mod_dir` | this mod's folder name and path |

Define a global `on_frame(frame)` to run every frame, and `on_shutdown()` to run on exit. If `on_frame` throws, the error is logged and that script's `on_frame` stops; the game keeps running. See `_sdk/example_main.lua`. Keep `on_frame` cheap: it runs on the render thread.

## Switches

- `MODS=0` turns the whole loader off.
- `MODS_DIR=<path>` uses another mods folder. The default is `mods/` next to the exe, or one folder up.
- `MODS_MENU_PAD=0` keeps the controller out of the mod menu (no View + Start).
