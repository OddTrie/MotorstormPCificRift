# Example: track remix (custom event)

Runs the Light Fantastic event on The Rift at evening, over 2 laps, with bikes and ATVs only.

```
python mods/example_track_remix/remix.py
```

Then enable the mod and pick Festival → Kanaloa Bay → Light Fantastic. The event is still listed in its old
spot, but it loads The Rift. It replaces the same ticket as `example_evening_race`, so don't enable both.

Options:

```
python mods/example_track_remix/remix.py --track badlands --sky morning --laps 3 --vehicles monster,bigrig
python mods/example_track_remix/remix.py --event air_time --track riptide --sky edge:evening --vehicles keep
```

- `--track`: kanaloa, sugarrush, mudslide, cascade, beachcomber, colossus, caldera, badlands, edge, paradise,
  rift, scorched, razorback, raingod, wildfire, riptide
- `--sky`: morning, midday, afternoon, evening. Use `<track>:<sky>` to borrow another track's sky.
- `--vehicles`: any of monster, bigrig, mudplugger, racetruck, rallycar, buggy, atv, bike, or `keep`
- `--event`: any ticket name in `data/events/tickets/`
- `--title`: the event name shown in menus

## How it works

An event is one XML file, `data/events/tickets/<event>.ticket`. `remix.py` extracts it from `ms2.psarc`
and changes these fields:

| Field | Controls |
|---|---|
| `World`, `AI_Folder` | track geometry (`worlds/<World>.rpk`) and AI racing lines |
| `Track_Name` | track name shown in menus |
| `Environment` | sky and lighting (`env/<name>.rpk`); any sky works on any track |
| `Gag_Abort_Volumes` | the track's `GagAbort1..N` trigger volumes |
| `Num_laps`, `TicketTitle` | lap count and event name |
| `<Bike>` … `<Monster>` | which classes the player may pick |
| `Grid` | each AI racer's `Character_Name` and `Vehicle_Class` (`Index` is the class number) |

Each AI driver only has vehicles for some classes. A driver put in a class they never race in a stock event
crashes the race load (the game looks for a missing `split_vehicles/_<livery>.rpk`). The script therefore
reads every stock ticket and only uses drivers who appear in that class. The player slot stays as it is,
because the player picks their own vehicle.

The game also looks for `data/events/<title>.gags`, `.packman` and `.race`. These hold scripted track
events and AI catch-up tuning. When the title changes they're missing, and the game races without them.

## Doing it by hand

```
python tools/psarc_extract.py <USRDIR>/ms2.psarc --out mods/my_event/files data/events/tickets/light_fantastic.ticket
```

Edit the fields above in `mods/my_event/files/data/events/tickets/light_fantastic.ticket`. For a track's
`World` name and sky names, copy them from one of that track's own tickets.
