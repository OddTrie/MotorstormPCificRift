# Example: autumn jungle (texture mod)

Turns Kanaloa Bay's palms, ferns, bushes and grass orange.

```
python mods/example_autumn_jungle/build.py
```

The built `files/worlds/track_happy_jungle.rpk` isn't shipped (it's game data), so run this once. Then
enable the mod and pick any Kanaloa Bay event, such as Light Fantastic.

## How it works

1. `tools/psarc_extract.py` pulls `worlds/track_happy_jungle.rpk` out of `ms2.psarc`.
2. `tools/rpk_inspect.py --dds` exports its textures as `<id>_<name>.dds`.
3. `build.py` recolours the foliage ones, picked by name.
4. `tools/rpk_pack.py` writes a new rpk with only those textures replaced.

## Doing it by hand

```
python tools/psarc_extract.py <USRDIR>/ms2.psarc --out work worlds/track_happy_jungle.rpk
python tools/rpk_inspect.py work/worlds/track_happy_jungle.rpk --dds work/tex
# edit some of work/tex/*.dds in GIMP / Paint.NET and save as DDS
# (DXT1/3/5 or 32-bit RGBA, any size), into work/out/
python tools/rpk_pack.py work/worlds/track_happy_jungle.rpk mods/my_mod/files/worlds/track_happy_jungle.rpk work/out
```

Only the DDS files you put in `work/out` are replaced; keep their `<id>_` prefix. Each track's rpk is
named in its event ticket (`World` field in `data/events/tickets/*.ticket`).
