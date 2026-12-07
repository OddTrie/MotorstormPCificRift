# Example: evening race

Replaces one game file: the ticket for the first festival event, **Light Fantastic** at Kanaloa Bay.

`build.py` pulls the original out of your own `ms2.psarc` and writes `files/data/events/tickets/light_fantastic.ticket` with three lines changed (the launcher runs it when you enable the mod, or run `python mods/example_evening_race/build.py`):

| field | original | here |
|---|---|---|
| `TicketTitle` | Light Fantastic | Light Fantastic (Evening) |
| `Environment` | `Track1a_KanaloaBay_Sky2_Midday` | `Track1a_KanaloaBay_Sky4_Evening` |
| `Num_laps` | 2 | 1 |

## Make your own

```
python tools/psarc_extract.py <disc>/PS3_GAME/USRDIR/ms2.psarc --list tickets/
python tools/psarc_extract.py <disc>/PS3_GAME/USRDIR/ms2.psarc --out mods/mymod/files data/events/tickets/<event>.ticket
```

Edit the copy in a text editor. Useful fields:

- `World`: the track (`track_happy_jungle` is Kanaloa Bay).
- `Environment`: the sky and lighting. Every track has `Sky1_Morning`, `Sky2_Midday`, `Sky3_Afternoon` and `Sky4_Evening` (list them with `--list env/`).
- `Num_laps`, `Num_Competitors`.
- `Bike`, `Atv`, `Buggy`, ... : which vehicle classes may enter.
