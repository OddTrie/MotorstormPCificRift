# Example: trainer

Cheats driven by Lua. Each one can be switched from three places:

- a hotkey in game: **F6** infinite boost, **F5** super boost, **F4** speedometer
- **F10** menu → `example_trainer`
- the launcher's cheat list

Hotkeys only register while the game window has focus and the F10 menu is closed.

| Cheat | What it does | Status |
|---|---|---|
| Infinite boost (F6) | Your boost never overheats. The AI's boost is unchanged | **Works.** Kanaloa Bay, ATV (trn5, trn13, 2026-12-14): heat stayed at 0–0.01 through boosts of 4 s and more; switched off mid-race, it rose to 1.0 again within 15 s |
| Super boost (F5) | Your boost pushes three times as hard. The AI's boost is unchanged. Turning it off puts the normal boost back | **Works.** Same track and vehicle (trn13): the game set the push to 22.5 (45 in a surge) instead of 7.5 (15); median speed 155 km/h with it on, 111 after it went off |
| Speedometer (F4) | A speed dial (km/h, 0-240) in the top-left corner while driving, through `ms.gauge`. Also logs `speed N km/h  pos x y z` once a second when the speed changes | **Works** (verify2, glyph5/glyph6, pcomp3/pcomp6) |

Before a race, and in menus, the log shows `player boost state not found (menu or loading?)` once. That is expected.

## How it finds things

Both boost cheats start from the player's Competitor object, `ms.player_competitor()` (found through the game's own pad reads, so it is right under the autopilot too):

- **Boost:** `Competitor + 0x191C` points to the vehicle's boost state. In it, `+0x00` is AccelBoost (the push while boosting), `+0x30` the heat (0 cold, 1 explodes), and `+0x20` / `+0x24` point to the vehicle type's record from `data/databases/boost.xml` (0xA0 bytes, AccelBoost at `+0x30`). Every vehicle has its own boost state, but all vehicles of one type share the record.
  - Infinite boost writes the heat back to 0 every frame.
  - Super boost can't just write AccelBoost: while boosting, the game sets it every frame from the record. So it copies the record into memory from `ms.alloc`, triples AccelBoost there, and points the player's boost state at the copy. Turning it off points it back at the shared record.
- **Position:** `Competitor + 0x3D0` holds the position `x y z 1.0`. The speedometer works out the speed from how far it moved over the last ~0.25 s.

`player()` falls back to the ELF global `0x012C4884` (a pointer to the player vehicle, position record at `+0x0DF0`) when no Competitor is known.

## Cheats that are not here

- **Speed, teleport:** the position and velocity in memory are outputs of the physics, rewritten every frame, so writing them does nothing (or wrecks the car). These need a code hook in the vehicle update, not a memory write.
- **No wreck:** the game decides a crash in code, from the collision, in the same frame.
- **Frozen timer:** freezing values that count at the race clock's rate never stopped the clock.

## How it is built

`patches.txt` has one section per cheat with **no writes**. They are switches only, so F10 and the launcher can list them. `main.lua` does the work each frame while `ms.cheat(name)` is on. The hotkeys flip the same switch with `ms.set_cheat`.
