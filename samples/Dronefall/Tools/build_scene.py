"""Makes what build_scene.ps1 feeds the editor to build Scenes/Main: the arena's heightmap
(Scenes/arena_height.png, 16 bit) and the editor script that creates the terrain from it, paints
it, places the props and the lights, and saves (Cache/build_scene.json).

Everything comes from the numbers below and one seed, so a run gives the same scene. Plain
Python 3, nothing to install.

The arena: a 128 m terrain. Low dunes inside a ring of cliffs (the play area is ARENA_RADIUS
across the middle); six relay pylons on a ring, boulders, wrecks and crates between them. What a
drone must fly around (and the player can't walk through) carries a Dronefall.Obstacle with its
radius.
"""

import json
import math
import os
import random
import struct
import sys
import zlib

SIZE = 128.0  # metres: one terrain tile of 256 quads at 0.5 m
SAMPLES = 257
HEIGHT_LOW, HEIGHT_HIGH = -20.0, 60.0  # what the image's 0 and 65535 mean
ARENA_RADIUS = 50.0
SEED = 7


def smoothstep(a, b, x):
    t = min(max((x - a) / (b - a), 0.0), 1.0)
    return t * t * (3.0 - 2.0 * t)


def lattice(ix, iz, seed):
    n = (ix * 374761393 + iz * 668265263 + seed * 2147483647) & 0xFFFFFFFF
    n = ((n ^ (n >> 13)) * 1274126177) & 0xFFFFFFFF
    return ((n ^ (n >> 16)) & 0xFFFF) / 65535.0


def noise(x, z, scale, seed):
    """Smooth value noise in 0..1, features about `scale` metres across."""
    x, z = x / scale, z / scale
    ix, iz = math.floor(x), math.floor(z)
    fx, fz = x - ix, z - iz
    fx, fz = fx * fx * (3 - 2 * fx), fz * fz * (3 - 2 * fz)
    a = lattice(ix, iz, seed) * (1 - fx) + lattice(ix + 1, iz, seed) * fx
    b = lattice(ix, iz + 1, seed) * (1 - fx) + lattice(ix + 1, iz + 1, seed) * fx
    return a * (1 - fz) + b * fz


def height(x, z):
    r = math.hypot(x, z)
    dunes = (noise(x, z, 26.0, 1) - 0.5) * 5.0 + (noise(x, z, 9.0, 2) - 0.5) * 1.2
    dunes *= smoothstep(6.0, 22.0, r)  # a flat start in the middle
    cliffs = smoothstep(ARENA_RADIUS, ARENA_RADIUS + 9.0, r) * (16.0 + noise(x, z, 14.0, 3) * 10.0)
    return dunes + cliffs


def write_png16(path, rows):
    raw = bytearray()
    for row in rows:
        raw.append(0)
        raw += struct.pack(">%dH" % len(row), *row)

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", len(rows[0]), len(rows), 16, 0, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(bytes(raw), 9)))
        f.write(chunk(b"IEND", b""))


def main():
    project = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    os.makedirs(os.path.join(project, "Scenes"), exist_ok=True)
    os.makedirs(os.path.join(project, "Cache"), exist_ok=True)

    # The image covers the whole terrain: its top row along the -z edge, left column along -x.
    rows = []
    for j in range(SAMPLES):
        z = -SIZE / 2 + SIZE * j / (SAMPLES - 1)
        row = []
        for i in range(SAMPLES):
            x = -SIZE / 2 + SIZE * i / (SAMPLES - 1)
            v = (height(x, z) - HEIGHT_LOW) / (HEIGHT_HIGH - HEIGHT_LOW)
            row.append(int(round(min(max(v, 0.0), 1.0) * 65535)))
        rows.append(row)
    write_png16(os.path.join(project, "Scenes", "arena_height.png"), rows)

    rng = random.Random(SEED)
    steps = []
    placed = []  # (x, z, radius): props keep apart

    def say(**message):
        steps.append(message)

    def wait(frames=2, **more):
        say(type="test.wait", frames=frames, **more)

    def free(x, z, radius):
        return all(math.hypot(x - px, z - pz) > radius + pr + 1.5 for px, pz, pr in placed)

    def prop(name, mesh, x, z, yaw, scale, collider=None, obstacle=0.0, sink=0.0):
        say(type="editor.entity.create", kind="primitive", mesh=mesh, name=name)
        wait()
        say(type="editor.transform.set", id=name, position=[round(x, 3), round(height(x, z) - sink, 3), round(z, 3)],
            rotation=[0, round(yaw, 1), 0], scale=[scale, scale, scale])
        if collider:
            say(type="editor.component.add", id=name, component=collider)
        if obstacle > 0:
            say(type="editor.component.add", id=name, component="Script:Dronefall.Obstacle")
            say(type="editor.script.set", id=name, **{"class": "Dronefall.Obstacle"}, values={"Radius": round(obstacle, 2)})
        placed.append((x, z, max(obstacle, 0.6)))

    def scatter(count, r0, r1, radius):
        """Free spots in a ring of the arena, away from what is already there."""
        made = 0
        while made < count:
            a, r = rng.uniform(0, math.tau), math.sqrt(rng.uniform(r0 * r0, r1 * r1))
            x, z = r * math.cos(a), r * math.sin(a)
            if free(x, z, radius):
                made += 1
                yield x, z

    # The game's scripts first: the editor knows Dronefall.Obstacle once they are built.
    wait(30, ms=1500)
    say(type="editor.scripts.build")
    wait(100000, build=True)

    # Terrain: the heightmap, dust everywhere, rock where it is steep.
    say(type="editor.terrain.create", tiles=1, spacing=0.5, heightMin=HEIGHT_LOW, heightMax=HEIGHT_HIGH, hills=0, height=0)
    wait(30, ms=500)
    for _ in range(2):  # (the first may only ask for the tiles to load)
        say(type="editor.terrain.import", image="arena_height.png", low=HEIGHT_LOW, high=HEIGHT_HIGH)
        wait(30, ms=500)
    say(type="editor.terrain.layer.add", name="Dust", generated="sand", surface="sand", tileSize=7, tintR=1.0, tintG=0.84, tintB=0.72)
    say(type="editor.terrain.layer.add", name="Cliff", generated="rock", surface="rock", tileSize=9, tintR=1.25, tintG=0.95, tintB=0.85)
    say(type="editor.terrain.generate.step.add", op="paint", name="Cliff where it is steep", slopeMin=24, slopeMax=90, slopeSoft=6,
        maskNoise=0.25, maskNoiseScale=12)
    say(type="editor.terrain.generate.run")
    wait(3000, generated=True)

    # The sun: low and warm, from the south-east.
    say(type="editor.entity.create", kind="light", light="directional", name="Sun")
    wait()
    say(type="editor.transform.set", id="Sun", position=[0, 30, 0], rotation=[-34, 128, 0], scale=[1, 1, 1])
    say(type="editor.light.set", id="Sun", color=[1.0, 0.8, 0.62], intensity=3.4, shadows=True)

    # Six relay pylons on a ring, each with its light.
    for k in range(6):
        a = math.tau * (k + 0.5) / 6
        x, z = 30.0 * math.cos(a), 30.0 * math.sin(a)
        prop(f"Pylon {k + 1}", "pylon_frame", x, z, rng.uniform(0, 360), 1.0, collider="MeshCollider", obstacle=1.0, sink=0.1)
        say(type="editor.entity.create", kind="primitive", mesh="pylon_light", name=f"Pylon {k + 1} Light", parent=f"Pylon {k + 1}")
        wait()
        say(type="editor.transform.set", id=f"Pylon {k + 1} Light", position=[0, 0, 0], rotation=[0, 0, 0], scale=[1, 1, 1])
        say(type="editor.entity.create", kind="light", light="point", name=f"Pylon {k + 1} Lamp", parent=f"Pylon {k + 1}")
        wait()
        say(type="editor.transform.set", id=f"Pylon {k + 1} Lamp", position=[0, 4.2, 0], rotation=[0, 0, 0], scale=[1, 1, 1])
        say(type="editor.light.set", id=f"Pylon {k + 1} Lamp", color=[0.25, 1.0, 0.8], intensity=40, range=16, shadows=False)

    n = 0
    for x, z in scatter(7, 12, 46, 2.6):
        n += 1
        s = round(rng.uniform(0.9, 1.5), 2)
        prop(f"Boulder {n}", "rock_a", x, z, rng.uniform(0, 360), s, collider="MeshCollider", obstacle=1.5 * s)
    for x, z in scatter(7, 12, 46, 1.6):
        n += 1
        s = round(rng.uniform(0.8, 1.3), 2)
        prop(f"Boulder {n}", "rock_b", x, z, rng.uniform(0, 360), s, collider="MeshCollider", obstacle=1.0 * s)
    n = 0
    for x, z in scatter(3, 14, 42, 2.4):
        n += 1
        prop(f"Wreck {n}", "wreck_hull", x, z, rng.uniform(0, 360), round(rng.uniform(1.0, 1.4), 2), collider="MeshCollider")
    n = 0
    for x, z in scatter(9, 8, 46, 1.0):
        n += 1
        prop(f"Crate {n}", "crate", x, z, rng.uniform(0, 360), round(rng.uniform(0.8, 1.1), 2), collider="BoxCollider", sink=0.05)
    n = 0
    # (the editor keeps room for 16 more of a mesh than the scene it opened had: two kinds)
    for mesh in ("rock_c", "rock_d"):
        for x, z in scatter(14, 6, 49, 0.7):
            n += 1
            prop(f"Stone {n}", mesh, x, z, rng.uniform(0, 360), round(rng.uniform(0.5, 1.3), 2))

    wait(10, ms=300)
    say(type="editor.scene.save")
    wait(30, ms=1500)
    # A look at it from above the rim (Cache/build_scene.png).
    say(type="test.view", position=[38, 30, 52], target=[0, 0, 0])
    wait(120, ms=2500)
    say(type="test.capture", path=os.path.join(project, "Cache", "build_scene.png").replace("\\", "/"), viewport=True)
    wait(5)
    say(type="test.exit")

    out = os.path.join(project, "Cache", "build_scene.json")
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write("[\n" + ",\n".join("  " + json.dumps(s) for s in steps) + "\n]\n")
    print(f"{len(steps)} editor steps -> {out}")


if __name__ == "__main__":
    sys.exit(main())
