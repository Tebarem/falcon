# Propeller

A tub with a propeller in it, and a hundred objects more at each press of Space: an example of
many bodies, and of physics on the GPU (`Physics.SetGpu`).

```powershell
build\profile\bin\falcon.exe --editor --project samples\Propeller
```

Then press Play. Once the editor has opened it, it also runs on its own (without `--editor`).

| Key | |
|---|---|
| Space | 100 objects more (hold: keep adding, up to 100,000) |
| Up, Down | the propeller faster, slower |
| G | physics: automatic, always on the GPU, always on the CPU |
| C | time both on what is in the tub |
| R | empty the tub |
| Right mouse drag, wheel | look around, nearer and farther |

Automatic runs a step on the GPU when it has 25,000 contacts or more: with fewer, the CPU is
faster. `project.falcon` sets that and how many bodies there can be (`"physics"`).

`PROPELLER_DEMO=<objects>` in the environment fills the tub by itself, logs the times of both on
the way and quits (`PROPELLER_HOLD=<seconds>`: after running on that long with all of them).
`Tools/build_scene.py` writes the scene.

Measured at 1600x900 on a Radeon RX 9060 XT and a Ryzen 5 7600X (`--hidden --profile`), all moving:

| Objects | Frames a second | A step on the GPU | on the CPU | Real time |
|---|---|---|---|---|
| 40,000 | 340 | 7 ms | 52 ms | yes |
| 70,000 | 240 | 13 ms | 95 ms | yes |
| 100,000 | 190 | 18 ms | 138 ms | no: 83% of the speed |

Steps run in the background of the frames, 60 a second in real time; when they take longer than that,
the objects move in slow motion and the frame rate stays. Nearly all of a step is the GPU's: the processor's own
part is 1 ms of it at 40,000 objects and 1.4 ms at 100,000. The nearest 1,024 cast shadows
(`--shadow-movers`).
