# Example: tall palms (geometry)

Stretches Kanaloa Bay's palm trees to 2.5× their height.

```
python mods/example_tall_palms/build.py
```

Then enable the mod and race at Kanaloa Bay (for example Festival → Kanaloa Bay → Light Fantastic). It replaces the
same `.rpk` as `example_autumn_jungle`, so don't enable both.

Options:

```
python mods/example_tall_palms/build.py --scale 4
python mods/example_tall_palms/build.py --match palmtree_large --scale 0.5     # only the large palms, half height
```

## How it works

`build.py` extracts `worlds/track_happy_jungle.rpk` from `ms2.psarc` and runs:

1. `rpk_mesh.py --export` on every mesh whose name contains `--match` (29 palm meshes, LODs included), one OBJ each
2. `scale_obj()`, which multiplies each vertex's y by `--scale` (and divides the normals' y, so lighting follows the new shape)
3. `rpk_mesh.py --import`, which writes the vertices back into the pack, recomputes each mesh's bounds, and stretches the trunks' Havok collision by the same 2.5x, so the whole tree is solid

For your own shapes, edit the exported OBJs in Blender instead of step 2; see "Editing meshes inside an `.rpk`" in
`mods/README.md`. You can add and delete vertices and faces; the collision follows the best move/scale/rotation
of the old vertices onto the new ones.
