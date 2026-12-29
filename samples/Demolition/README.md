# Demolition

A city by the sea, and ways to be rid of it. All of it breaks: 52 buildings with their rooms, the streets, the
cars, trees, lamps and benches, some 21,000 parts that come apart into 450,000 pieces, of which up to 78,000 lie
or fly about at once, each a body of its own. An example of many bodies made at once and drawn as the scene's own
meshes, of particles and sounds made from a script, and of physics on the GPU.

```powershell
build\profile\bin\falcon.exe --editor --project samples\Demolition
```

Then press Play. Once the editor has opened it, it also runs on its own (without `--editor`).

It runs in a browser too, with WebGPU (`./build.ps1 -Preset web -Run`; "In a browser" in `docs/building.md`).

| Key | |
|---|---|
| Left mouse button | a charge where it points |
| Space | blow up the building in the middle of the view |
| B | bring it down as a demolition crew would: its columns, from one end to the other |
| N | the whole city, one building after the other |
| R | build it all again |
| T | slow motion |
| Right mouse drag, wheel, WASD | look around, nearer and farther, move |

How it works:

- `Tools/build_scene.py` makes the city; nothing of it is modelled by hand. `Tools/city/sheets.py` draws a sheet of
  textures for each style of building (from the engine's CC0 materials), `kit.py` makes the 91 parts (window bays,
  slabs with what stands on them, cars), `shapes.py` cuts each into pieces with their own inner faces, and
  `layout.py` says what stands where. It writes models (`Assets/City`), the scene, and `Scripts/CityParts.cs`:
  where each piece is in its part.
- `Scripts/City.cs` breaks it. Standing, a part is one static mesh with a box collider. A blast's front that
  reaches it, or enough falling on it, disables it and puts its pieces in its place in the same step
  (`Physics.SpawnPieces`). What nothing holds up any more (from the ground up: walls and columns on those below,
  slabs on them) falls as it is, and breaks where it lands. The oldest pieces make room for new ones.

What the pieces sound like is the engine's doing: hits that are alike and close together are one sound (Groups, in
`docs/audio.md`), or a million of them in 12 seconds would leave no voice for the explosion.

`DEMOLITION_DEMO=blast`, `=collapse`, `=flatten` (the whole city), `=rebuild` (a blast, undone in the middle of it), `=shore` (only looks out to sea) or `=street` in the environment does it by
itself, logs what it cost and quits. The sounds are Kenney's (CC0, `Assets/Audio/LICENSE-Kenney.txt`).

Measured at 1600x900 on a Radeon RX 9060 XT and a Ryzen 5 7600X (`--hidden --profile`), from the first charge on:

| | Pieces made | Frames a second | Longest frame | Steps a second (60: real time) |
|---|---|---|---|---|
| Brought down (12 s) | 10,000 | 360 | 13 ms | 60 |
| Blown up (12 s) | 36,000 | 258 | 12 ms | 60 |
| The whole city (32 s) | 153,000 | 220 | 17 ms | 58 |
