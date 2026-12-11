# The sample game: Dronefall

`samples/Dronefall` is a small, complete game made with the engine: you fly a hover-bot round an
arena, your weapons fire by themselves, drones come in their hundreds, and you hold out for eight
minutes. Everything in it is made from scratch and can be shipped with the engine: the models are
generated from text, the scene is built by a script, the music is synthesized, and the sound clips
are CC0.

It is the example to read for how a game is put together on Falcon: a simulation on ticks, views
that draw it, pooled prefab copies, particle effects, an HTML UI, sounds, and a build that runs on
its own.

## Play it

Open the project in the editor and press Play, or run it on its own once the editor has opened it
(that is what cooks the scene and builds the scripts):

```powershell
build\profile\bin\falcon.exe --editor --project samples\Dronefall
build\profile\bin\falcon.exe --project samples\Dronefall
```

| Key | |
|---|---|
| W A S D | move (relative to the camera) |
| Mouse, wheel | orbit the camera, move it in and out |
| Space | jump |
| Left Shift | dash (nothing hurts you while it lasts) |
| 1 2 3 | pick an upgrade when you level up |
| Enter | start, restart |
| P | pause |
| F3 | frame time, CPU, RAM and GPU |
| F6 F7 F8 F9 | for trying things out: fill the arena, give every weapon, call the Carrier, let the game play itself |

Drones drop shards; shards are experience; each level offers three upgrades. The four weapons
(Bolt, Orbit Saws, Arc, Pulse) and the five passives (Thrusters, Plating, Magnet, Overclock,
Amplifier) have five levels each. The Gnat rams, the Brute is slow and tough, the Spitter keeps its
distance and shoots, and the Carrier arrives at 6:30 and launches Gnats. The run is won when the
Carrier is down or the clock reaches 8:00.

## How it is built

**The simulation runs in ticks** (`GameSystem.OnFixedUpdate`, 60 a second) and never reads frame
time. Its state is plain arrays: the horde (`Scripts/Horde.cs`: up to 640 drones, each a slot in its
arrays, with a grid for "what is near here"), the shots and shards (`Scripts/Flock.cs`), the
weapons' clocks (`Scripts/Weapons.cs`), the levels (`Scripts/Progress.cs`) and the run
(`Scripts/Run.cs`). `Simulation` in `Scripts/Weapons.cs` steps them in one fixed order. The player
is the one entity with physics: a `CharacterMover` driven through `IPredicted<PlayerInput>`
(`Scripts/Player.cs`), so its controls are one small struct per tick.

**The run has its own random numbers** (`Dice` in `Scripts/Run.cs`): each depends only on the
run's seed, its tick and how many were drawn before in that tick. A run with the same seed and the
same input comes out the same, whenever it starts and at any frame rate.

**Views draw what the simulation says**, between its last two ticks (`Scripts/Blend.cs`), and
write nothing back: `HordeView`, `CombatView` (bolts, saws, lightning, shockwaves, shards),
`PlayerView` (the bot has no skeleton: its rigid parts are posed by code), `FollowCamera`. Each
thing on screen is a copy of a one-mesh prefab taken from a pool (`Scripts/Pool.cs`) and put back
when it goes, never created or destroyed during a fight. The prefabs say how many copies can be
alive (`"pool"`) and keep them out of the traced scene (`"traced": false`), which is what lets 500
drones move every frame without waking the GI
(see [Particles and decals](particles-decals.md)).

**Effects and sound come from cues.** The simulation leaves a list of what happened in the tick
(`Scripts/Feedback.cs`); `Scripts/Effects.cs` turns each into sparks, a flash with a light, smoke,
a scorch decal, a sound and some camera shake. The five particle effects are shared by the whole
arena: a burst asks one for particles with `Particles.Emit` and a `ParticleController` moves them
to where the thing happened, so a hundred explosions cost no entities.

**The screens are a page** (`UI/Game`): HUD, level-up cards, title, pause and end screens.
`Scripts/Screens.cs` sends it the run's state when it changes and the HUD's numbers ten times a
second (`Ui.Send`), and takes what is clicked (`Ui.TryReceive`). Every choice has a key too,
because in the editor's Play the page is only looked at.

**Starting up.** Run on its own, a game starts a few frames before its terrain's tiles are loaded,
and their collision arrives a few frames after their heights. `DronefallGame.Begin`
(`Scripts/Game.cs`) therefore waits until `Terrain.HeightAt` answers and a `Physics.Raycast` down
hits the ground before it makes the player; a player made earlier falls through the world.

## The game playing itself

`Scripts/Demo.cs` is a pilot that writes the same `PlayerInput` a player would. F9 turns it on
while playing. Started from the environment it is also how the game is measured and tested:

| Variable | |
|---|---|
| `DRONEFALL_DEMO=<speed>` | start a run at once on the pilot, at that many times real time (at most 16) |
| `DRONEFALL_SEED=<n>` | the run's seed (1 without it) |
| `DRONEFALL_DEMO_UNTIL=<seconds>` | quit that far into the run |

Such a run logs a line every half minute with a checksum of the whole simulation. Two runs with
the same seed print the same lines, also between the editor's build of the scripts and the
NativeAOT one that **File > Build Game** makes.

```powershell
$env:DRONEFALL_DEMO = 16; $env:DRONEFALL_SEED = 3
build\profile\bin\falcon.exe --hidden --project samples\Dronefall --frames 100000
```

The tests `sample_game_*` (see `runtime/CMakeLists.txt`) copy the project as a checkout has it,
open it in the editor (which cooks the scene and builds the scripts), play it twice on the pilot
and compare the lines.

## Where its content comes from

Nothing in the project is drawn or placed by hand; `Tools/` rebuilds all of it. What the tools
write is committed, so you need none of them to play.

| Tool | Makes | Needs |
|---|---|---|
| `Tools/build_models.ps1` | `Assets/Models/*.glb` from `Tools/models/*.forma` | Sculta (`scripts/fetch-sculta.ps1` builds it; GPL, used as a tool only) |
| `Tools/build_scene.ps1` | `Scenes/Main` (terrain, props, lights) through a hidden editor | Python 3 |
| `Tools/build_effects.py` | the particle prefabs, their sprites and materials, the `.fsound` files | Python 3 with Pillow and NumPy |
| `Tools/build_music.py` | `Assets/Audio/Music/loop.ogg` | Python 3 with NumPy, ffmpeg |

The cooked scene (`Scenes/Main.fpak`, `.fvt`), `Cache/` and `Build/` are not committed: the editor
makes them when it opens the project.

## Cost

Measured on the development machine (profile build, 1600x900, 500 drones alive and the player
moving): a frame's CPU work is about 3 ms, of which the game's scripts take 0.3 ms; the GPU frame
is about 5.8 ms, of which probe GI is 3.3 ms (the camera travelling) and particles 0.02 ms.

## Licences

The game's code, models, scene, effects and music are part of the engine's repository and under
its MIT licence. The sound clips in `Assets/Audio/Clips` are from Kenney's Sci-Fi Sounds, Impact
Sounds and Interface Sounds packs (CC0): `Assets/Audio/LICENSE-Kenney.txt`.
