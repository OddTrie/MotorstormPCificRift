# Example: collision check (Lua memory reads)

Proves in game that a geometry mod's collision was loaded: after the track loads, it finds the track's Havok
collision in guest memory and checks that every modded rigid body points at the new shapes and that those shapes
hold the new values. By default it checks `example_tall_palms`.

```
python mods/example_tall_palms/build.py
python mods/example_collision_check/build.py
```

Then enable both mods and race at Kanaloa Bay (for example Festival → Kanaloa Bay → Light Fantastic). Within a few
seconds of the race loading, the game log shows:

```
[mod:example_collision_check] modded collision at 0x16229E50: bodies on modded shape 24, on original 0, other 0 | floats modded 72, original 0, neither 0
[mod:example_collision_check] PASS: all 24 bodies use the modded collision (72 floats match)
```

A `FAIL` line means the game loaded something else: an old cache (delete `mods/_cache/`), another mod replacing the
same `.rpk` lower in `mods.toml`, or an unmodded copy of the collision.

To check your own mesh mod, point it at your pack and the bodies to check:

```
python mods/example_collision_check/build.py --rpk mods/my_mod/files/worlds/track_happy_jungle.rpk --match rock
```

## How it works

`build.py` extracts the original `track_happy_jungle.rpk`, compares its Havok collision with the modded pack's
(`tools/rpk_havok.py` reads both), and writes `expect.lua`:

- `bodies`: each matching `hkpRigidBody`'s offset in the Havok data section, and the shape it should point to
- `words`: every collision float the mod changed, with its original and modded value
- `sig_mod` / `sig_orig`: the longest run of changed bytes, modded and original, used as the search key

Havok packfiles load in place, so the data section sits in guest memory byte for byte as in the file, except that
its pointers become absolute guest addresses. `main.lua` uses the Lua API from `mods/README.md`:

1. `on_frame` walks the 4 GB guest space in 1 MB blocks, skipping unmapped ones with `ms.valid`, and reads mapped
   ones with `ms.read_bytes` (6 per frame, so a full sweep takes about 3 seconds and the game doesn't stutter)
2. `string.find(block, sig, 1, true)` looks for either search key; a hit minus `sig_off` is the section's address
3. `ms.read32` on each body's shape pointer and `ms.readf` on each changed float are compared with `expect.lua`

The original search key finding a match means an unmodded copy of the collision is loaded, which is reported as a
failure. Each copy is reported once; a new address after a restart of the race is checked again.
